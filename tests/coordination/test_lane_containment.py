import hashlib, importlib.util, json, math, os, random, re, shutil, subprocess, sys, threading, time
from datetime import datetime
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CANDIDATE = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"
DOC = ROOT / "docs" / "lane-containment.md"
pytestmark = pytest.mark.skipif(sys.platform != "win32", reason="Windows Job Object contract")
PWSH = "pwsh.exe"


def _skip_or_fail_in_hosted_ci(message):
    # CI-MQ-SELF-HOSTED-RUNNERS-1 r3 (sol r2 blocker 3), the pattern of test_safety_lint_parity.py: a machine setting this file cannot work
    # under skips on a developer machine and FAILS in a GitHub Actions job. The hosted runner has none of these settings (484 passed, 0
    # skipped in run 51926877827), so on a self-hosted runner a skip would leave the required check green with fewer tests.
    if os.environ.get("GITHUB_ACTIONS") == "true":
        pytest.fail(f"{message} -- CI must not skip this test: fix this setting on the runner")
    pytest.skip(message)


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


def stop_exact(item):
    if identity(item["pid"]) == item["createdUtc"]:
        subprocess.run([PWSH,"-NoProfile","-NonInteractive","-Command",f"Stop-Process -Id {int(item['pid'])} -Force"],timeout=PWSH_PROBE_TIMEOUT_SEC,check=False)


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
    foreach($x in @('-NoProfile','-NonInteractive','-Command',"Set-Content -LiteralPath '$env:MLV_FIXTURE_MCP_HOLD_PID' -Value `$PID; Start-Sleep -Seconds $env:MLV_FIXTURE_MCP_LIST_HOLD_PIPE_SECONDS")){[void]$hp.ArgumentList.Add($x)}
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
  foreach($x in @('-NoProfile','-NonInteractive','-Command',"Set-Content -LiteralPath '$env:MLV_FIXTURE_HOLD_PID' -Value `$PID; Start-Sleep -Seconds $env:MLV_FIXTURE_HOLD_PIPE_SECONDS")){[void]$hp.ArgumentList.Add($x)}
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


@pytest.mark.parametrize("fraction", ["", ".5", ".7072559", ".707255900"])
def test_codex_lane_receipt_keeps_the_catalogue_stamp_text_exactly(fixture_tree, fraction):
    # LANE-MODEL-CURRENCY-SOL-6-2-1: a short stamp became a date and reached the receipt as '12/04/2026 03:29:38'.
    stamp=time.strftime("%Y-%m-%dT%H:%M:%S",time.gmtime())+fraction+"Z"
    cache=fixture_tree["root"]/"models_cache.json"
    write_codex_models_cache(cache,("gpt-6-sol",),fetched_at=stamp)
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    r=run_lane(cmd,dict(env,MLV_CODEX_MODELS_CACHE=str(cache)))
    assert r.returncode==0,(r.stdout,r.stderr)
    assert json.loads(receipt.read_text(encoding="utf-8"))["codexModelsFetchedAt"]==stamp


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
        if " " in str(inner): _skip_or_fail_in_hosted_ci(f"the unquoted extensionless target needs a space-free fixture path (TEMP); got {inner}")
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


_DELAYED_EXPANSION_SETTING = r"Software\Microsoft\Command Processor, value DelayedExpansion, HKCU over HKLM"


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
    if _registry_delayed_expansion_on(): _skip_or_fail_in_hosted_ci(f"this host turns cmd.exe delayed expansion on ({_DELAYED_EXPANSION_SETTING}); the refusal case is covered by the delayed-shim tests")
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
    if _registry_delayed_expansion_on(): _skip_or_fail_in_hosted_ci(f"this host turns cmd.exe delayed expansion on ({_DELAYED_EXPANSION_SETTING}), so every '!' path is refused before this shape matters")
    inner=fixture_tree["root"]/"inner"
    if " " in str(inner): _skip_or_fail_in_hosted_ci(f"the unquoted glued target needs a space-free fixture path (TEMP); got {inner}")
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
    if _registry_delayed_expansion_on(): _skip_or_fail_in_hosted_ci(f"this host turns cmd.exe delayed expansion on ({_DELAYED_EXPANSION_SETTING}), so every '!' path is refused before this shape matters")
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
    _skip_or_fail_in_hosted_ci("no free drive letter for a subst root")


_SPACED = {"root": Path(r"C:\Runner Temp\fixture")}
_MACHINE_GUARDS = {  # guard -> (what the machine reports, the call that reaches the guard, the setting the message names)
    "delayed expansion, default run dir": (True, lambda tmp: test_a_default_style_run_dir_with_a_bang_attaches_and_verifies_when_delayed_expansion_is_off(None), "DelayedExpansion"),
    "delayed expansion, glued token": (True, lambda tmp: test_r11_fable_b1_a_redirection_glued_to_the_command_token_never_certifies_a_file_codex_did_not_read(None), "DelayedExpansion"),
    "delayed expansion, replaced shim": (True, lambda tmp: test_r11_sol_b2_a_shim_replaced_after_inspection_never_certifies_a_file_codex_did_not_read(None), "DelayedExpansion"),
    "space, glued token": (False, lambda tmp: test_r11_fable_b1_a_redirection_glued_to_the_command_token_never_certifies_a_file_codex_did_not_read(_SPACED), "space-free fixture path"),
    "space, extensionless target": (False, lambda tmp: test_a_run_dir_cmd_would_rewrite_never_certifies_a_file_codex_did_not_read(_SPACED, "!OS!", "Windows_NT", "2>nul-inner"), "space-free fixture path"),
    "no drive letter": (False, lambda tmp: _free_drive_letter(), "no free drive letter"),
    "no subst": (False, lambda tmp: test_r12_a1_a_drive_root_path_entry_is_searched(tmp), "subst unavailable"),
}


@pytest.mark.parametrize("ci", [True, False])
@pytest.mark.parametrize("guard", sorted(_MACHINE_GUARDS))
def test_a_machine_setting_fails_a_ci_job_and_only_skips_on_a_developer_machine(monkeypatch, tmp_path, guard, ci):
    # CI-MQ-SELF-HOSTED-RUNNERS-1 r3 (sol r2 blocker 3): on 7d1dae3f every ci=True row is a skip, so the required check stayed green without the test.
    delayed, call, named = _MACHINE_GUARDS[guard]
    if ci: monkeypatch.setenv("GITHUB_ACTIONS", "true")
    else: monkeypatch.delenv("GITHUB_ACTIONS", raising=False)
    monkeypatch.setitem(globals(), "_registry_delayed_expansion_on", lambda: delayed)
    if guard=="no drive letter": monkeypatch.setattr(os.path, "exists", lambda p: True)
    if guard=="no subst":
        monkeypatch.setitem(globals(), "_free_drive_letter", lambda: "Q")
        monkeypatch.setattr(subprocess, "run", lambda *a, **k: subprocess.CompletedProcess(a, 1, "", "refused"))
    with pytest.raises((pytest.fail.Exception, pytest.skip.Exception)) as caught:
        call(tmp_path)
    monkeypatch.undo()
    assert isinstance(caught.value, pytest.fail.Exception if ci else pytest.skip.Exception), repr(caught.value)
    assert named in str(caught.value), str(caught.value)


def test_r12_a1_a_drive_root_path_entry_is_searched(tmp_path):
    # adversary A1 on c4f381a7, literal shape: PATH=<root>:\;<later dir>, a node.exe in both, the npm template with no node.exe beside it.
    # GetDirectoryName('Q:\node.exe')='Q:\' was compared with GetFullPath('Q:\').TrimEnd('\')='Q:', so the root entry was skipped and the
    # later node selected; siblings: a bare program name in a one-line shim (refused 'does not exist' when the root is the only entry).
    script=tmp_path/"node_modules"/"@openai"/"codex"/"bin"/"codex.js"; script.parent.mkdir(parents=True); script.write_text("//",encoding="ascii")
    rootdir=tmp_path/"r"; rootdir.mkdir(); (rootdir/"node.exe").write_bytes(b"MZ"); (rootdir/"codex.exe").write_bytes(b"MZ")
    later=tmp_path/"p2"; later.mkdir(); (later/"node.exe").write_bytes(b"MZ")
    letter=_free_drive_letter()
    made=subprocess.run(["subst",f"{letter}:",str(rootdir)],capture_output=True,text=True)
    if made.returncode!=0: _skip_or_fail_in_hosted_ci(f"subst unavailable: {made.stdout}{made.stderr}")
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
    script.write_text("param($Snap)\n$t=$env:MLV_FIXTURE_READER_PID+'.tmp'; Set-Content -LiteralPath $t -Value $PID; Move-Item -LiteralPath $t -Destination $env:MLV_FIXTURE_READER_PID\n"
                      "$end=(Get-Date).AddSeconds(90); while((Get-Date) -lt $end){ try { $h=[IO.File]::Open($Snap,'Open','Read','None'); $h.Dispose(); Set-Content -LiteralPath $env:MLV_FIXTURE_READER_WROTE -Value 'wrote'; break } catch { Start-Sleep -Milliseconds 100 } }\nStart-Sleep -Seconds 90\n",encoding="ascii")
    env=dict(env); env["MLV_FIXTURE_READER_SCRIPT"]=str(script); env["MLV_FIXTURE_READER_PID"]=str(root/"reader.pid"); env["MLV_FIXTURE_READER_WROTE"]=str(root/"reader.wrote")
    return env


def _reader_pid(root):
    return int((root/"reader.pid").read_text(encoding="utf-8-sig").strip())


def _pid_alive(pid):
    r=subprocess.run([PWSH,"-NoProfile","-NonInteractive","-Command",f"if(Get-Process -Id {int(pid)} -ErrorAction SilentlyContinue){{exit 0}};exit 3"],capture_output=True,timeout=PWSH_PROBE_TIMEOUT_SEC)
    return r.returncode==0


def _stop_pid(pid):
    subprocess.run([PWSH,"-NoProfile","-NonInteractive","-Command",f"Stop-Process -Id {int(pid)} -Force -ErrorAction SilentlyContinue"],capture_output=True,timeout=PWSH_PROBE_TIMEOUT_SEC,check=False)


def _assert_the_reader_was_gone_before_release(root, q):
    pid=_reader_pid(root)
    try:
        time.sleep(1.5)
        assert not (root/"reader.wrote").exists(), "the hold was released while a descendant holding the snapshot path was alive: it took the snapshot"
        assert not _pid_alive(pid), "a descendant holding the snapshot path outlived the lane"
        assert q.get("imageHoldRelease")=="released",q
    finally:
        _stop_pid(pid)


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
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="terra")
    cmd[cmd.index("-TimeoutSec")+1]="3"
    env=dict(env); env["MLV_CODEX_MODELS_CACHE"]=str(cache)
    with _OplockedFile(fixture_tree["shim"]) as lock:
        r=run_lane(cmd+["-ImagePaths",str(png)],env,timeout=max(LANE_RUN_TIMEOUT_SEC,90))
        assert lock.broken(), "the launcher never asked for the shim's data, so this test exercised nothing"
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert r.returncode==124,(r.returncode,q)
    assert "codex-shim-unreadable" not in (q["failure"] or ""),q


def test_r13_iter2_a1_sibling_the_mcp_probe_starts_no_process_after_its_deadline_and_stays_a_timeout(fixture_tree):
    # adversary A1 sibling: a shim re-hash that used up the probe's budget still started the probe's process, and the expiry read as codex-mcp-list-unreadable.
    root=fixture_tree["root"]
    # CI-FLAKE-LANE-CONTAINMENT-MCP-PROBE-DEADLINE-127-1: a 1 ms budget alone is host-speed dependent. The pre-start check compares a whole-millisecond stopwatch
    # with it, so a host that finishes the shim re-hash in under 1 ms reads 0 ms, starts the probe, and the probe's own expiry is codex-mcp-list-unreadable (127,
    # pinned elsewhere as the contract for a probe that ran) -- seen on three hosted jobs. The delay below sits between the stopwatch start and that check, so the
    # budget is spent on any host and this test pins only the branch it names.
    old="$probeBudgetMs = [math]::Max(1, $TimeoutMs)"
    check="        if ($probeSw.ElapsedMilliseconds -ge $probeBudgetMs) { throw [TimeoutException]::new('launch-budget-exhausted') }\n"
    def mutation(text):
        assert text.count(old)==1, "the probe budget moved; update this fixture mutation"
        assert text.count(check)==1, "the probe's pre-start deadline check moved; update this fixture mutation"
        text=text.replace(old,"$probeBudgetMs = 1")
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
    pid=int(hold.read_text(encoding="utf-8-sig").strip())
    try:
        assert _pid_alive(pid), "this test needs a descendant alive after the lane ended"
        q=json.loads(receipt.read_text(encoding="utf-8"))
        assert r.returncode!=0 and "fixture-late-stream-failure" in (q["failure"] or ""),(r.returncode,q)
        assert q["codexDirectChildStop"]=="uncertain:already-exited",q
        assert "codex-direct-child-uncertain:already-exited" in q["failure"],q
    finally:
        _stop_pid(pid)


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
], ids=["exit-nonzero","unparseable","not-an-array","nameless-entry","unsafe-name"])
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
    cmd,env,receipt=prepare(fixture_tree,"normal",lane="sol")
    budget_sec=10; hold_sec=40
    cmd[cmd.index("-TimeoutSec")+1]=str(budget_sec)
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
        if hold_pid.exists():
            subprocess.run(["taskkill","/F","/PID",hold_pid.read_text(encoding="utf-8-sig").strip()],capture_output=True,check=False)
    elapsed=time.monotonic()-started
    assert r.returncode!=0,out.read_text(encoding="utf-8",errors="replace")
    q=json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"]=="failed"
    assert "codex-mcp-list-unreadable: output streams did not close within" in (q["failure"] or ""), q["failure"]
    assert "a descendant may hold the pipe" in q["failure"], q["failure"]
    assert elapsed<budget_sec+10, f"refusal took {elapsed:.1f}s against a {budget_sec}s probe budget (descendant held the pipe {hold_sec}s)"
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
        if hold_pid.exists():
            subprocess.run(["taskkill","/F","/T","/PID",hold_pid.read_text(encoding="utf-8-sig").strip()],capture_output=True,check=False)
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
              editing=False, keep_low_effort=False):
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
    def mutation(text):
        for m in mutations: text = m(text)
        return text
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation, editing=editing,
                                allowed_tools="Read,Write" if editing else "")
    if pin is not False:
        (root / "codex-pin.json").write_text(pin if isinstance(pin, str) else json.dumps(pin), encoding="utf-8")
    if not keep_low_effort:
        i = cmd.index("-ReasoningEffort"); del cmd[i:i+2]
    # The version probes share a quarter of the lane's limit, at most 10 s. 120 s gives these pwsh shims all of it on a slow host.
    cmd[cmd.index("-TimeoutSec") + 1] = "120"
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
])
def test_codex_pin_unusable_falls_back_to_the_global_codex_with_the_named_reason(fixture_tree, case, state):
    kw = {"no-pin": dict(pin=False), "exe-missing": dict(create_exe=False),
          "version-mismatch": dict(exe_version="9.9.8-fixture"), "unparseable-pin": dict(pin="{not json"),
          "path-in-version": dict(pin={"version": "..\\..\\evil", "windowsSandbox": "elevated"}),
          "bad-sandbox": dict(pin={"version": PIN_VERSION, "windowsSandbox": "danger-full-access"}),
          "sandbox-case": dict(pin={"version": PIN_VERSION, "windowsSandbox": "Elevated"}),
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


def test_codex_pin_version_is_the_one_the_workstation_setup_installs_and_promotes():
    # Without -Version the promoter takes the GLOBAL codex version, so a checklist that leaves it out
    # can put another version into the tracked pin after setup installed this one.
    version = json.loads((ROOT / "tools" / "coordination" / "codex-pin.json").read_text(encoding="utf-8"))["version"]
    setup = (ROOT / "tools" / "workstation" / "Setup-MlvWorkstation.ps1").read_text(encoding="utf-8")
    readme = (ROOT / "tools" / "workstation" / "README.md").read_text(encoding="utf-8")
    assert f"[string]$CodexPinVersion = '{version}'" in setup
    assert f"(lanes pinned to {version})" in setup
    assert "'--prefix', $pinDir, \"@openai/codex@$CodexPinVersion\"" in setup
    assert f"codex lane pin {version} |" in readme
    setup_calls = [l for l in setup.splitlines() if "Promote-CodexPin.ps1" in l]
    readme_calls = [l for l in readme.splitlines() if "Promote-CodexPin.ps1" in l]
    # A literal, not $CodexPinVersion: an override there must not make the owner promote another version.
    assert setup_calls and all(f"-Version {version} " in l for l in setup_calls), setup_calls
    assert readme_calls and all(f"-Version {version}`" in l for l in readme_calls), readme_calls


def test_lane_containment_egress_table_says_what_was_measured_on_the_pinned_codex():
    # CoS #998 G3: pinned lanes run the pin's build, so each egress row says whether it was measured on it.
    version = json.loads((ROOT / "tools" / "coordination" / "codex-pin.json").read_text(encoding="utf-8"))["version"]
    doc = (ROOT / "docs" / "lane-containment.md").read_text(encoding="utf-8")
    table = doc[doc.index("| Probe | Unsandboxed control |"):].split("\n\n", 1)[0].splitlines()
    assert table[0].endswith(f"| Measured on the pinned {version} |"), table[0]
    assert len(table) == 7 and all(re.match(r"(yes|no)\b", l.split("|")[-2].strip()) for l in table[2:]), table


# r23: a pwsh below 7.5 has no ConvertFrom-Json -DateKind. This stand-in hides the parameter, so date-shaped strings
# are converted exactly as they are there.
PWSH_74_CONVERTFROM_JSON = r'''function ConvertFrom-Json {
    [CmdletBinding()]
    param([Parameter(ValueFromPipeline = $true, Position = 0)][AllowEmptyString()][string]$InputObject, [switch]$NoEnumerate, [switch]$AsHashtable)
    begin { $parts = [System.Collections.Generic.List[string]]::new() }
    process { $parts.Add($InputObject) }
    end { Microsoft.PowerShell.Utility\ConvertFrom-Json -InputObject ($parts -join "`n") -NoEnumerate:$NoEnumerate -AsHashtable:$AsHashtable }
}
'''


@pytest.mark.parametrize("fraction", [".5", ".7072559"])
def test_codex_lane_receipt_keeps_the_stamp_text_on_a_pwsh_without_datekind(fixture_tree, fraction):
    stamp = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime()) + fraction + "Z"
    cache = fixture_tree["root"] / "models_cache.json"
    write_codex_models_cache(cache, ("gpt-6-sol",), fetched_at=stamp)

    def mutation(text):
        anchor = "$RESOLVE_CODEX_TIER_SCRIPT = Join-Path $PSScriptRoot 'resolve-codex-tier.py'"
        assert text.count(anchor) == 1
        return text.replace(anchor, anchor + "\n" + PWSH_74_CONVERTFROM_JSON)

    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol", mutation=mutation)
    r = run_lane(cmd, dict(env, MLV_CODEX_MODELS_CACHE=str(cache)))
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert json.loads(receipt.read_text(encoding="utf-8"))["codexModelsFetchedAt"] == stamp


@pytest.mark.parametrize("fraction", [".5", ".7072559"])
def test_codex_pin_promoter_keeps_the_stamp_text_on_a_pwsh_without_datekind(tmp_path, fraction):
    stamp = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime()) + fraction + "Z"
    cache = tmp_path / "promoter-models-cache.json"
    write_codex_models_cache(cache, ("gpt-6-sol",), fetched_at=stamp)
    copy_dir = tmp_path / "promoter-74"; copy_dir.mkdir()
    (copy_dir / "resolve-codex-tier.py").write_bytes((ROOT / "tools" / "coordination" / "resolve-codex-tier.py").read_bytes())
    text = PROMOTER.read_text(encoding="utf-8")
    anchor = "$CLEANUP_BUDGET_SEC = 10\n"
    assert text.count(anchor) == 1
    (copy_dir / "Promote-CodexPin.ps1").write_text(text.replace(anchor, anchor + PWSH_74_CONVERTFROM_JSON), encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, promoter=copy_dir / "Promote-CodexPin.ps1",
                                           extra_args=["-ModelsCache", str(cache), "-Tiers", "sol"])
    assert code == 0, log
    assert json.loads(pin.read_text(encoding="utf-8"))["modelsFetchedAt"] == stamp


def _ps_function(path, name):
    # The source of one top-level function, cut by brace depth at column 0.
    lines = path.read_text(encoding="utf-8").splitlines()
    start = lines.index("function %s {" % name)
    end = next(i for i in range(start + 1, len(lines)) if lines[i] == "}")
    return "\n".join(lines[start:end + 1]) + "\n"


TIER_RESULT_SCRIPTS = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1",
                       ROOT / "tools" / "coordination" / "Promote-CodexPin.ps1",
                       ROOT / "tools" / "workstation" / "Setup-MlvWorkstation.ps1")


def _resolver_parses_stamp(text):
    # The resolver's own verdict on a fetched_at text, from the tracked script.
    spec = importlib.util.spec_from_file_location("resolve_codex_tier_oracle", ROOT / "tools" / "coordination" / "resolve-codex-tier.py")
    module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
    return module._parse_fetched_at(text) is not None


def _tier_result_cases():
    # Generated resolver results. The oracle is Python's json module: every accepted string must come back unchanged.
    # r25: a stamp the resolver itself refuses is refused by the readers too.
    rng = random.Random(998)
    cases = []
    for i in range(160):
        tier = rng.choice(["sol", "luna", "astra", "terra"])
        fraction = "" if i % 10 == 0 else "." + "".join(rng.choice("0123456789") for _ in range(i % 10))
        zone = rng.choice(["Z", "+00:00", "-06:00", "+05:30", ""])
        stamp = "%04d-%02d-%02dT%02d:%02d:%02d%s%s" % (rng.randint(2000, 2099), rng.randint(1, 12), rng.randint(1, 28),
                                                      rng.randint(0, 23), rng.randint(0, 59), rng.randint(0, 59), fraction, zone)
        version = ".".join(str(rng.randint(0, 40)) for _ in range(rng.randint(1, 3)))
        doc = {"ok": True, "tier": tier, "resolvedModel": "gpt-%s-%s" % (version, tier),
               "fetchedAt": rng.choice([stamp, stamp, stamp, None, "2026-12-04", "/Date(0)/"]),
               "clientVersion": rng.choice(["0.168.0", None, stamp])}
        accepted = doc["fetchedAt"] is None or _resolver_parses_stamp(doc["fetchedAt"])
        cases.append({"text": json.dumps(doc), "tier": tier, "want": doc if accepted else "throws"})
    good ={"ok": True, "tier": "luna", "resolvedModel": "gpt-6-luna", "fetchedAt": None, "clientVersion": None}
    refused = [json.dumps([good]), json.dumps(dict(good, resolvedModel="gpt-6.3-astra")), json.dumps(dict(good, resolvedModel=None)),
               json.dumps(dict(good, resolvedModel=["gpt-6-luna"])), json.dumps(dict(good, resolvedModel="gpt-6-luna\n")),
               json.dumps(dict(good, resolvedModel="GPT-6-LUNA")), json.dumps(dict(good, fetchedAt=12)),
               json.dumps(dict(good, clientVersion={"v": 1})), "{broken", "", "null", '"text"',
               # r24 (A7): a second spelling of a key, a repeated key, and an answer for another tier or for none.
               '{"ok":false,"OK":true,"tier":"luna","resolvedModel":"gpt-6-luna"}',
               '{"OK":false,"ok":true,"tier":"luna","resolvedModel":"gpt-6-luna"}',
               '{"ok":false,"ok":true,"tier":"luna","resolvedModel":"gpt-6-luna"}',
               '{"ok":true,"tier":"luna","resolvedModel":"gpt-6-luna","ResolvedModel":"gpt-9-luna"}',
               # r33 (sol 4): ok together with an error, of any JSON type and in any spelling of the key.
               *(json.dumps(dict(good, error=e)) for e in ("cache-stale", "", ["cache-stale"], {}, False, 0)), json.dumps(dict(good, Error="cache-stale")),
               json.dumps(dict(good, tier="astra")), json.dumps(dict(good, tier="LUNA")), json.dumps(dict(good, tier=None)),
               json.dumps({k: v for k, v in good.items() if k != "tier"})]
    cases += [{"text": t, "tier": "luna", "want": "throws"} for t in refused] + [{"text": json.dumps(dict(good, error=None)), "tier": "luna", "want": good}]
    not_ok = [json.dumps(dict(good, ok=v)) for v in ("false", "true", 1, 0, False, None)] + ["{}"]
    cases += [{"text": t, "tier": "luna", "want": "not-ok"} for t in not_ok]
    return cases


def _read_tier_results(tmp_path, script, cases):
    (tmp_path / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
    driver = tmp_path / "driver.ps1"
    driver.write_text(
        "$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n"
        + _ps_function(script, "ConvertFrom-CodexTierResult")
        + "$doc=[System.Text.Json.JsonDocument]::Parse([IO.File]::ReadAllText($args[0]))\n"
        "$out=foreach($c in $doc.RootElement.EnumerateArray()){\n"
        "  try{ $r=ConvertFrom-CodexTierResult -Text $c.GetProperty('text').GetString() -Tier $c.GetProperty('tier').GetString()\n"
        "    [ordered]@{ok=$r.Ok; model=$r.Model; fetchedAt=$r.FetchedAt; clientVersion=$r.ClientVersion; threw=$false} }\n"
        "  catch{ [ordered]@{threw=$true} }\n}\n"
        "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 3))\n", encoding="ascii")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path / "cases.json"),
                        str(tmp_path / "out.json")], text=True, capture_output=True, timeout=120)
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads((tmp_path / "out.json").read_text(encoding="utf-8-sig"))
    assert len(got) == len(cases)
    return got


@pytest.mark.parametrize("script", TIER_RESULT_SCRIPTS, ids=lambda p: p.name)
def test_codex_tier_result_reader_matches_the_json_oracle(tmp_path, script):
    cases = _tier_result_cases()
    for case, result in zip(cases, _read_tier_results(tmp_path, script, cases)):
        want = case["want"]
        if want == "throws":
            assert result["threw"], (case["text"], result)
        elif want == "not-ok":
            assert not result["threw"] and result["ok"] is False, (case["text"], result)
        else:
            assert result == {"ok": True, "model": want["resolvedModel"], "fetchedAt": want["fetchedAt"],
                              "clientVersion": want["clientVersion"], "threw": False}, (case["text"], result)


def test_codex_tier_result_reader_is_the_same_in_the_launcher_the_promoter_and_the_setup():
    first, second, third = (_ps_function(p, "ConvertFrom-CodexTierResult") for p in TIER_RESULT_SCRIPTS)
    assert first == second == third


OUT_OF_RANGE_STAMP = "2026-12-26T08:51:28+00:60"


def _stamp_table():
    good = ["2026-12-26T08:51:28Z", "2026-12-26T08:51:28z", "2026-12-26T08:51:28.489538500Z", "2026-12-26T08:51:28.5+05:30",
            "2026-12-26T23:59:59-23:59", "2024-02-29T00:00:00+00:00", "0001-01-01T00:00:00Z", "9999-12-31T23:59:59Z", " 2026-12-26T08:51:28Z\n"]
    bad = [OUT_OF_RANGE_STAMP, "2026-12-26T08:51:28+24:00", "2026-12-26T24:00:00Z", "2026-12-26T08:60:28Z", "2026-12-26T08:51:60Z",
           "2026-02-29T00:00:00Z", "2026-13-01T00:00:00Z", "2026-00-10T00:00:00Z", "2026-04-31T00:00:00Z", "0000-01-01T00:00:00Z",
           "2026-12-26T08:51:28", "2026-12-26", "2026-12-26 08:51:28Z", "2026-12-26t08:51:28Z", "2026-12-26T08:51:28.Z",
           "2026-12-26T08:51:28 Z", "2026-W52-6T08:51:28Z", "20261226T085128Z", "2026-12-26T08:51:28+0000", "2026-12-26T08:51:28ZZ", "", "/Date(0)/"]
    rng = random.Random(25)
    parts = {"y": ["0000", "0001", "2024", "2026", "2100", "9999", "26"], "m": ["00", "01", "02", "04", "12", "13", "2"],
             "d": ["00", "01", "28", "29", "30", "31", "32"], "H": ["00", "09", "19", "23", "24"], "M": ["00", "59", "60"], "S": ["00", "59", "60"],
             "f": ["", ".", ".1", ".123456", ".1234567", ".123456789012", ",5"], "z": ["Z", "z", "+00:00", "-00:59", "+00:60", "+23:59", "-24:00", "+19:30", "+1:00", ""],
             "a": ["", "", "", " ", "\t", "\n", "\x1c", "\x1f", "\x85", "\xa0", "\u2028", "\u3000", "\u200b", "\ufeff", "\x00", "\u0661"]}
    usual = {"y": "2026", "m": "12", "d": "26", "H": "08", "M": "51", "S": "28", "f": ".5", "z": "Z", "a": ""}
    made = []
    for i in range(1500):
        # One or two fields leave the usual value, so that a single wrong field decides most rows.
        p = dict(usual)
        for key in rng.sample(sorted(parts), rng.choice([1, 1, 2, 3])): p[key] = rng.choice(parts[key])
        text = "%s-%s-%sT%s:%s:%s%s%s" % tuple(p[k] for k in "ymdHMSfz")
        made.append(text + p["a"] if i % 2 else p["a"] + text)
    return good, bad, made


@pytest.mark.parametrize("script", TIER_RESULT_SCRIPTS, ids=lambda p: p.name)
def test_codex_tier_result_reader_and_the_resolver_agree_on_every_stamp(tmp_path, script):
    # r25 (sol 4): the readers checked the JSON type of fetchedAt and kept its text, but let a zone of +00:60 through.
    good, bad, made = _stamp_table()
    assert all(map(_resolver_parses_stamp, good)) and not any(map(_resolver_parses_stamp, bad))
    stamps = good + bad + made
    accepted = [_resolver_parses_stamp(s) for s in stamps]
    assert 300 < sum(accepted) < 1300, "the generated stamps must hold plenty of both kinds"
    cases = [{"text": json.dumps({"ok": True, "tier": "sol", "resolvedModel": "gpt-6.2-sol", "fetchedAt": s}), "tier": "sol"} for s in stamps]
    for stamp, ok, result in zip(stamps, accepted, _read_tier_results(tmp_path, script, cases)):
        assert result["threw"] is not ok, (stamp, result)
        assert not ok or result["fetchedAt"] == stamp, (stamp, result)


OUT_OF_RANGE_RESOLVER = "import json\nprint(json.dumps({'ok': True, 'tier': 'sol', 'resolvedModel': 'gpt-6.2-sol', 'fetchedAt': '%s'}))\n" % OUT_OF_RANGE_STAMP


def test_codex_lane_refuses_a_resolver_stamp_out_of_range(fixture_tree):
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol")
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text(OUT_OF_RANGE_RESOLVER, encoding="utf-8")
    r = run_lane(cmd, env)
    assert r.returncode != 0, (r.stdout, r.stderr)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert "codex-tier-resolution-failed" in (q["failure"] or "") and OUT_OF_RANGE_STAMP in q["failure"], q["failure"]
    assert q["codexModelsFetchedAt"] is None and q["resolvedModel"] == "unknown"


def test_codex_pin_promoter_refuses_a_resolver_stamp_out_of_range(tmp_path):
    copy_dir = tmp_path / "promoter"; copy_dir.mkdir()
    (copy_dir / "Promote-CodexPin.ps1").write_bytes(PROMOTER.read_bytes())
    (copy_dir / "resolve-codex-tier.py").write_text(OUT_OF_RANGE_RESOLVER, encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, promoter=copy_dir / "Promote-CodexPin.ps1", extra_args=["-Tiers", "sol"])
    assert code == 18 and "malformed resolver output" in ev["result"], log
    assert not pin.exists()


# r33 (sol 4): the literal answer.
OK_AND_ERROR = '{"ok":true,"tier":"sol","resolvedModel":"gpt-6.2-sol","fetchedAt":"2026-12-30T08:00:00Z","error":"cache-stale"}'


def test_codex_pin_promoter_refuses_a_resolver_answer_that_carries_an_error(tmp_path):
    copy_dir = tmp_path / "promoter"; copy_dir.mkdir()
    (copy_dir / "Promote-CodexPin.ps1").write_bytes(PROMOTER.read_bytes())
    (copy_dir / "resolve-codex-tier.py").write_text("print(%r)\n" % OK_AND_ERROR, encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, promoter=copy_dir / "Promote-CodexPin.ps1", extra_args=["-Tiers", "sol"])
    assert code == 18 and step["model-sol"]["outcome"].startswith("FAILED") and "cache-stale" in step["model-sol"]["stdoutTail"], log
    assert not pin.exists()


def test_codex_lane_refuses_a_resolver_answer_that_carries_an_error(fixture_tree):
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol")
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text("print(%r)\n" % OK_AND_ERROR, encoding="utf-8")
    r = run_lane(cmd, env)
    assert r.returncode != 0, (r.stdout, r.stderr)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert "resolver result says ok and also an error: cache-stale" in (q["failure"] or "") and q["resolvedModel"] == "unknown", q["failure"]


def test_codex_lane_refuses_a_resolver_result_for_another_tier_or_with_a_string_ok(fixture_tree):
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol")
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text(
        "import json\nprint(json.dumps({'ok': 'false', 'tier': 'astra', 'resolvedModel': 'gpt-6.3-astra'}))\n", encoding="utf-8")
    r = run_lane(cmd, env)
    assert r.returncode != 0, (r.stdout, r.stderr)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"] == "failed" and "codex-tier-resolution-failed" in (q["failure"] or ""), q
    assert q["resolvedModel"] == "unknown"


# r23 (A2): the pin keeps the entry it replaced as `previous`, so a host that has not installed the new version yet
# keeps its proven private codex and that codex's sandbox.
PREVIOUS_VERSION = "8.8.8-fixture"


def _previous_entry(**over):
    entry = {"version": PREVIOUS_VERSION, "windowsSandbox": "elevated", "probedModels": ["gpt-6-sol"]}
    entry.update(over)
    return entry


def _previous_pin_case(fixture_tree, previous, current_exe=False, current_reports=PIN_VERSION,
                       previous_exe=True, previous_reports=PREVIOUS_VERSION, current=None, version_delay_sec=0):
    pin = {"schema": "mlv-app/codex-pin/v1", "version": PIN_VERSION, "windowsSandbox": "elevated",
           "probedModels": ["gpt-6-sol"], "previous": previous}
    pin.update(current or {})
    cmd, env, receipt, pinned = _pin_case(fixture_tree, pin=pin, create_exe=current_exe, exe_version=current_reports)
    root = fixture_tree["root"]
    old = root / "codex-pin" / PREVIOUS_VERSION / "node_modules" / ".bin" / "codex.cmd"
    if previous_exe:
        old.parent.mkdir(parents=True)
        child = root / "previous-child.ps1"
        child.write_text(
            f"if($args.Count -ge 1 -and $args[0] -eq '--version'){{Start-Sleep -Seconds {version_delay_sec}; [Console]::Out.Write(\"codex-cli {previous_reports}`n\"); exit 0}}\n"
            "'previous'|Set-Content -Encoding ascii -LiteralPath $env:MLV_FIXTURE_VIA\n"
            + fixture_tree["child"].read_text(encoding="ascii"), encoding="ascii")
        old.write_text(f'@echo off\r\n"{PWSH}" -NoProfile -NonInteractive -File "{child}" %*\r\n', encoding="ascii")
    env["MLV_FIXTURE_CODEX_VERSION"] = "1.2.3"
    return cmd, env, receipt, old


@pytest.mark.parametrize("case", ["new-exe-missing", "new-exe-wrong-version"])
def test_codex_pin_keeps_the_previous_private_codex_until_the_new_one_is_installed(fixture_tree, case):
    kw = {} if case == "new-exe-missing" else {"current_exe": True, "current_reports": "9.9.8-fixture"}
    cmd, env, receipt, old = _previous_pin_case(fixture_tree, _previous_entry(), **kw)
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert (fixture_tree["root"] / "via.txt").read_text(encoding="ascii").strip() == "previous"
    stamp = q["codexExe"]
    assert stamp["pinState"] == "PINNED_PREVIOUS", stamp
    assert stamp["path"] == str(old) and stamp["version"] == PREVIOUS_VERSION == stamp["pinVersion"], stamp
    assert q["authority"]["windowsSandbox"] == "elevated" == stamp["pinWindowsSandbox"]
    lines = [l for l in r.stdout.splitlines() if "[codex-pin]" in l]
    assert len(lines) == 1 and "PINNED_PREVIOUS" in lines[0], r.stdout


@pytest.mark.parametrize("case,state", [
    ("model-unprobed-by-previous", "PIN_MODEL_UNPROBED"),
    ("previous-exe-missing", "PIN_EXE_MISSING"),
    ("previous-wrong-version", "PIN_EXE_MISSING"),
    ("previous-path-in-version", "PIN_EXE_MISSING"),
    ("previous-bad-sandbox", "PIN_EXE_MISSING"),
    ("previous-not-an-object", "PIN_EXE_MISSING"),
    ("current-invalid", "PIN_INVALID"),
])
def test_codex_pin_previous_entry_never_widens_what_was_proven(fixture_tree, case, state):
    kw = {"model-unprobed-by-previous": dict(previous=_previous_entry(probedModels=["gpt-6-luna"])),
          "previous-exe-missing": dict(previous=_previous_entry(), previous_exe=False),
          "previous-wrong-version": dict(previous=_previous_entry(), previous_reports="8.8.7-fixture"),
          "previous-path-in-version": dict(previous=_previous_entry(version="..\\codex-pin\\" + PREVIOUS_VERSION)),
          "previous-bad-sandbox": dict(previous=_previous_entry(windowsSandbox="danger-full-access")),
          "previous-not-an-object": dict(previous=PREVIOUS_VERSION),
          "current-invalid": dict(previous=_previous_entry(), current={"windowsSandbox": "Elevated"})}[case]
    cmd, env, receipt, old = _previous_pin_case(fixture_tree, **kw)
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert not (fixture_tree["root"] / "via.txt").exists(), "no private codex may run"
    assert q["codexExe"]["pinState"] == state, q["codexExe"]
    assert q["authority"]["windowsSandbox"] == "unelevated"


def test_codex_pin_previous_version_check_is_part_of_the_lane_time(fixture_tree):
    # r24 (A4): the check ran before the lane's clock started, so its wait was in no budget and in no receipt.
    # The copy writes down what the clock says right after it was started for the launch.
    cmd, env, receipt, old = _previous_pin_case(fixture_tree, _previous_entry(), version_delay_sec=6)
    launcher = Path(cmd[cmd.index("-File") + 1]); text = launcher.read_text(encoding="utf-8")
    seen = fixture_tree["root"] / "clock.txt"; anchor = "\n$exitCode   = -999\n"
    assert text.count(anchor) == 1
    launcher.write_text(text.replace(anchor, "\n[IO.File]::WriteAllText('%s', [string][int]$sw.Elapsed.TotalMilliseconds)%s" % (
        str(seen).replace("'", "''"), anchor)), encoding="utf-8")
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert q["codexExe"]["pinState"] == "PINNED_PREVIOUS", q["codexExe"]
    assert int(seen.read_text(encoding="utf-8")) >= 6000 and q["durationSec"] >= 6


def test_codex_pin_previous_version_check_never_outlives_the_lane_budget(tmp_path):
    # A fake clock and a fake version check: every budget, time already spent and check duration, on both sides of each bound.
    budgets = [0, 1, 500, 1000, 3999, 4000, 4001, 14999, 15000, 15001, 30000, 900000, 2147483000]
    spents = [0, 1, 999, 1000, 1001, 14000, 15000, 16000, 899999, 900001]
    durations = [0, 1, 999, 1000, 1001, 4000, 14999, 15000, 15001, 60000]
    cases = [[b, s, d] for b in budgets for s in spents for d in durations]
    (tmp_path / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
    launcher = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"
    driver = tmp_path / "driver.ps1"
    driver.write_text(
        "$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n"
        "$CODEX_PIN_VERSION_PATTERN='^[0-9]+\\.[0-9]+\\.[0-9]+$'; $CODEX_PIN_WINDOWS_SANDBOXES=@('elevated'); $CODEX_PIN_EXE_RELATIVE='codex.cmd'\n"
        + _ps_function(launcher, "Use-PreviousCodexPin")
        + "function Get-CodexCliVersion { param([string]$CodexExe,[int]$TimeoutMs=15000)\n"
        "  $script:given=$TimeoutMs; $took=[math]::Min($script:duration,$TimeoutMs)\n"
        "  if($script:clock.Running){$script:clock.Elapsed=$script:clock.Elapsed.Add([timespan]::FromMilliseconds($took))}\n"
        "  if($script:duration -lt $TimeoutMs){'1.0.0'} else {$null} }\n"
        "$pin=[pscustomobject]@{previous=[pscustomobject]@{version='1.0.0';windowsSandbox='elevated';probedModels=@('gpt-6-sol')}}\n"
        "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
        # A launcher whose check takes no clock runs too, so that it fails on the numbers.
        "  $timed=(Get-Command Use-PreviousCodexPin).Parameters.ContainsKey('Clock')\n"
        "  $script:clock=[pscustomobject]@{Elapsed=[timespan]::FromMilliseconds($c[1]);Running=$false}\n"
        "  $script:clock | Add-Member ScriptMethod Start {$this.Running=$true}; $script:clock | Add-Member ScriptMethod Stop {$this.Running=$false}\n"
        "  $script:duration=$c[2]; $script:given=$null\n"
        "  $stamp=[ordered]@{pinState='PIN_EXE_MISSING';detail='';path='';version=$null;pinVersion=$null;pinWindowsSandbox=$null;probedModels=@()}\n"
        "  $time=if($timed){@{Clock=$script:clock;BudgetMs=$c[0]}}else{@{}}\n"
        "  $exe=Use-PreviousCodexPin -Stamp $stamp -Pin $pin -PinRoot 'C:\\x' @time\n"
        "  ,@($script:given,$script:clock.Elapsed.TotalMilliseconds,[int]$script:clock.Running,[int]($null -ne $exe))\n}\n"
        "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Compress))\n", encoding="ascii")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path / "cases.json"),
                        str(tmp_path / "out.json")], text=True, capture_output=True, timeout=180)
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads((tmp_path / "out.json").read_text(encoding="utf-8-sig"))
    assert len(got) == len(cases) == 1300
    for (budget, spent, duration), (given, elapsed, running, used) in zip(cases, got):
        left = max(0, budget - spent)
        case = (budget, spent, duration, given, elapsed)
        assert given == min(15000, left), case
        assert elapsed == spent + min(duration, given) and not running, case
        assert elapsed <= max(budget, spent), case
        assert used == (duration < given), case


# r25 (sol 1, 2): what a real child does when it is asked for its version. {pid} is a file, {version} what it answers.
_HOLDER = ("$p=[Diagnostics.ProcessStartInfo]::new([Environment]::ProcessPath); $p.UseShellExecute=$false\n"
           "foreach($x in @('-NoProfile','-NonInteractive','-Command',\"Set-Content -LiteralPath '{pid}' -Value `$PID; Start-Sleep -Seconds 90\")){{[void]$p.ArgumentList.Add($x)}}\n"
           "[void][Diagnostics.Process]::Start($p)\n"
           "$end=(Get-Date).AddSeconds(30); while(-not (Test-Path -LiteralPath '{pid}') -and (Get-Date) -lt $end){{Start-Sleep -Milliseconds 50}}\n")
VERSION_CHILD = {"slow": "Start-Sleep -Seconds {delay}; [Console]::Out.Write(\"codex-cli {version}`n\"); exit 0\n",
                 "never": "Set-Content -LiteralPath '{pid}' -Value $PID; Start-Sleep -Seconds 600\n",
                 "output-stays-open": _HOLDER + "[Console]::Out.Write(\"codex-cli {version}`n\"); exit 0\n"}


def _version_child(case, pid_file, version, delay=14):
    return VERSION_CHILD[case].format(pid=str(pid_file).replace("'", "''"), version=version, delay=delay)


def _run_to_file(cmd, out, pid_file, timeout, env=None):
    # To a file, not a pipe: the process that holds the probe's output also inherits this run's own. -> (exit code or None, text, still running)
    alive = False
    with open(out, "wb") as sink:
        try: code = subprocess.run(cmd, env=env, stdout=sink, stderr=subprocess.STDOUT, timeout=timeout).returncode
        except subprocess.TimeoutExpired: code = None
    if pid_file.exists():
        pid = pid_file.read_text(encoding="utf-8-sig").strip()
        alive = pid in subprocess.run(["tasklist", "/NH", "/FO", "CSV", "/FI", "PID eq " + pid], capture_output=True, text=True).stdout
        if alive: subprocess.run(["taskkill", "/F", "/T", "/PID", pid], capture_output=True, check=False)
    return code, out.read_text(encoding="utf-8", errors="replace"), alive


def _slow_version_lane(fixture_tree, case, installed, timeout_sec, delay=14):
    cmd, env, receipt, old = _previous_pin_case(fixture_tree, _previous_entry(), current_exe=installed == "current", previous_exe=installed == "previous")
    root = fixture_tree["root"]; pid_file = root / "version-child.pid"; seen = root / "clock.txt"
    child = root / ("pinned-child.ps1" if installed == "current" else "previous-child.ps1")
    version = PIN_VERSION if installed == "current" else PREVIOUS_VERSION
    child.write_text("if($args.Count -ge 1 -and $args[0] -eq '--version'){\n" + _version_child(case, pid_file, version, delay) + "}\n" + child.read_text(encoding="ascii"), encoding="ascii")
    launcher = Path(cmd[cmd.index("-File") + 1]); text = launcher.read_text(encoding="utf-8"); anchor = "\n$exitCode   = -999\n"
    assert text.count(anchor) == 1
    launcher.write_text(text.replace(anchor, "\n[IO.File]::WriteAllText('%s', [string][int]$sw.Elapsed.TotalMilliseconds)%s" % (
        str(seen).replace("'", "''"), anchor)), encoding="utf-8")
    cmd[cmd.index("-TimeoutSec") + 1] = str(timeout_sec)
    code, log, alive = _run_to_file(cmd, root / "lane.log", pid_file, 60, env)
    assert code is not None, "the launcher was still waiting after 60 s"
    return code, log, alive, int(seen.read_text(encoding="utf-8")), json.loads(receipt.read_text(encoding="utf-8"))


@pytest.mark.parametrize("installed,state", [("previous", "PIN_EXE_MISSING"), ("current", "PIN_VERSION_MISMATCH")])
@pytest.mark.parametrize("case", sorted(VERSION_CHILD))
def test_codex_lane_runs_on_when_an_installed_codex_gives_no_version_in_time(fixture_tree, case, installed, state):
    # 40 s lane: a quarter is 10 s. The global codex is healthy, so the lane runs on it, as with any missing answer.
    code, log, alive, clock_ms, q = _slow_version_lane(fixture_tree, case, installed, 40)
    assert code == 0, log
    stamp = q["codexExe"]
    assert stamp["pinState"] == state and stamp["path"] == str(fixture_tree["shim"]), stamp
    assert stamp["version"] is None and "ran out of time (limit for all probes of this launch: 10000 ms)" in stamp["detail"], stamp
    assert clock_ms < 13000 and not (fixture_tree["root"] / "via.txt").exists(), clock_ms
    assert case != "never" or not alive, "the child that never answered must be ended"


def test_codex_lane_of_five_seconds_keeps_three_quarters_of_them(fixture_tree):
    # sol's input: -TimeoutSec 5, only the previous codex installed, its --version takes 6 s. Whether these pwsh shims finish a
    # lane in what is left depends on the host, so this row reads the clock; the 40 s rows above show that the lane runs.
    code, log, alive, clock_ms, q = _slow_version_lane(fixture_tree, "slow", "previous", 5, delay=6)
    assert clock_ms < 3500, clock_ms
    assert q["codexExe"]["pinState"] == "PIN_EXE_MISSING" and q["codexExe"]["version"] is None, q["codexExe"]
    assert "limit for all probes of this launch: 1250 ms" in q["codexExe"]["detail"], q["codexExe"]


@pytest.mark.parametrize("case,state", [("pinned-exe", "PIN_EXE_MISSING"), ("pinned-exe-with-previous", "PINNED_PREVIOUS"), ("pin-file", "PIN_ABSENT")])
def test_codex_lane_runs_on_when_the_check_for_the_pin_throws(fixture_tree, case, state):
    # r27 (sol 1): "Access is denied" from this check ended the launcher before the end of the clock, the fallback and the receipt.
    cmd, env, receipt, old = _previous_pin_case(fixture_tree, _previous_entry(), current_exe=True, previous_exe=case.endswith("previous"))
    root = fixture_tree["root"]; seen = root / "clock.txt"
    launcher = Path(cmd[cmd.index("-File") + 1]); text = launcher.read_text(encoding="utf-8")
    before, after = "\nfunction Resolve-CodexExe {\n", "\n$exitCode   = -999\n"
    assert text.count(before) == 1 and text.count(after) == 1
    denied = "*\\codex-pin.json*" if case == "pin-file" else "*\\%s\\*codex.cmd*" % PIN_VERSION
    text = text.replace(before, "\nfunction Test-Path { if(\"$args\" -like '%s'){throw [UnauthorizedAccessException]::new('Access is denied')}; "
                                "Microsoft.PowerShell.Management\\Test-Path @args }%s" % (denied, before))
    launcher.write_text(text.replace(after, "\n[IO.File]::WriteAllText('%s', [string]$CODEX_VERSION_PROBE.Clock.IsRunning)%s" % (str(seen).replace("'", "''"), after)), encoding="utf-8")
    r = subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=60)
    assert receipt.exists(), (r.returncode, r.stdout, r.stderr)
    q = json.loads(receipt.read_text(encoding="utf-8")); stamp = q["codexExe"]
    assert r.returncode == 0 and stamp["pinState"] == state and "Access is denied" in stamp["detail"], (r.stdout, r.stderr, stamp)
    assert stamp["path"] == str(old if case.endswith("previous") else fixture_tree["shim"]), stamp
    assert (root / "via.txt").exists() is case.endswith("previous") and seen.read_text(encoding="utf-8") == "False"


# A clock, a child and its output pipe that only move $script:now, in ms. The functions under test run unchanged except for
# the calls that would read the real clock or start a real process.
FAKE_TIME_PS1 = r'''$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest
$script:now=0.0; $script:touched=0; $script:answerMs=0; $script:holdMs=0; $script:startMs=0; $script:readMs=0; $script:fault=''
$script:exitCode=0; $script:errHoldMs=0; $script:errText=''; $script:checkMs=0; $script:there=$true; $script:started=0; $script:outText="codex-cli 1.0.0`n"
function New-FakeClock([bool]$Run=$false) {
  $c=[pscustomobject]@{Acc=0.0;At=$(if($Run){$script:now}else{$null})}
  $c | Add-Member ScriptMethod Start {if($null -eq $this.At){$this.At=$script:now}}
  $c | Add-Member ScriptMethod Stop {if($null -ne $this.At){$this.Acc+=$script:now-$this.At;$this.At=$null}}
  $c | Add-Member ScriptProperty ExactMs {$this.Acc+$(if($null -ne $this.At){$script:now-$this.At}else{0.0})}
  $c | Add-Member ScriptProperty ElapsedMilliseconds {[int64][math]::Floor($this.ExactMs)}
  $c | Add-Member ScriptProperty Elapsed {[timespan]::FromMilliseconds($this.ExactMs)}
  $c }
function Get-FakeTicks {[int64]($script:now*[System.Diagnostics.Stopwatch]::Frequency/1000.0)}
function New-FakeChild {
  $script:started++; $script:now+=$script:startMs
  if($script:fault -match 'start'){throw [ComponentModel.Win32Exception]::new(5,'start-was-denied')}
  $task=[pscustomobject]@{}
  $task | Add-Member ScriptMethod Wait {param($ms) if($script:fault -match 'stdout'){throw [IO.IOException]::new('output-was-lost')}; $script:now+=[math]::Min($script:holdMs,$ms); $script:holdMs -le $ms}
  $task | Add-Member ScriptProperty Result {$script:now+=$script:readMs; if($script:holdMs -gt 0 -and -not $script:bounded){$script:now+=$script:holdMs}; $script:outText}
  $pipe=[pscustomobject]@{Task=$task}; $pipe | Add-Member ScriptMethod Close {}
  $pipe | Add-Member ScriptMethod ReadToEndAsync {if($script:fault -match 'open'){throw [IO.IOException]::new('output-was-not-opened')}; $this.Task}
  # r28: the error stream has a text and an end of its own: errHoldMs after the child has ended.
  $errTask=[pscustomobject]@{Until=$script:now+$script:answerMs+$script:errHoldMs;Result=$script:errText}
  $errTask | Add-Member ScriptMethod Wait {param($ms) if($script:fault -match 'stderr'){throw [IO.IOException]::new('error-text-was-lost')}; $left=[math]::Max(0.0,$this.Until-$script:now); $script:now+=[math]::Min($left,$ms); $left -le $ms}
  $errPipe=[pscustomobject]@{Task=$errTask}; $errPipe | Add-Member ScriptMethod ReadToEndAsync {$this.Task}
  $p=[pscustomobject]@{StandardInput=$pipe;StandardOutput=$pipe;StandardError=$errPipe;ExitCode=$script:exitCode}
  $p | Add-Member ScriptMethod WaitForExit {param($ms) if($null -eq $ms){return $true}; $script:now+=[math]::Min($script:answerMs,$ms); $script:answerMs -le $ms}
  $p | Add-Member ScriptMethod Kill {param($tree) $script:killed=$tree; if($script:fault -match 'kill'){throw [ComponentModel.Win32Exception]::new(5,'kill-was-denied')}}; $p | Add-Member ScriptMethod Dispose {}
  $p }
function Test-Path {param($LiteralPath,$PathType) $script:touched++; $script:now+=$script:checkMs; $script:there}
'''


def _fake_time(text):
    for real, fake in (("[System.Diagnostics.Stopwatch]::GetTimestamp()", "(Get-FakeTicks)"), ("[System.Diagnostics.Stopwatch]::StartNew()", "(New-FakeClock $true)"),
                       ("[System.Diagnostics.Stopwatch]::new()", "(New-FakeClock)"), ("[System.Diagnostics.Process]::Start($vPsi)", "(New-FakeChild)"),
                       ("[System.Diagnostics.Process]::Start($psi)", "New-FakeChild")):
        text = text.replace(real, fake)
    return text


def _run_fake_time(tmp_path, body, cases):
    (tmp_path / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
    driver = tmp_path / "driver.ps1"; driver.write_text(FAKE_TIME_PS1 + body, encoding="ascii")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path / "cases.json"), str(tmp_path / "out.json")],
                       text=True, capture_output=True, timeout=300)
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads((tmp_path / "out.json").read_text(encoding="utf-8-sig"))
    assert len(got) == len(cases)
    return got


def test_codex_version_probes_together_never_outlive_their_limit(tmp_path):
    # Three probes of one launch, on both sides of every bound: the lane's limit, how long each child takes, how long its
    # output stays open, and (from the second probe on) how much of the lane's own time is left.
    launcher = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"
    declared = [l for l in launcher.read_text(encoding="utf-8").splitlines() if l.startswith("$CODEX_VERSION_PROBE = ")]
    lanes = [0, 1, 4, 5, 39, 40, 41, 900, 2147483]; takes = [0, 249, 250, 251, 1249, 1251, 9999, 10000, 10001, 60000]
    cases = [[t, a, b, h, left] for t in lanes for a in takes for b in (0, 250, 1000, 9750, 60000) for h in (0, 1, 60000) for left in (-1, 0, 700)]
    body = (_fake_time(_ps_function(launcher, "Get-CodexShimDeadline") + _ps_function(launcher, "Get-CodexCliVersion"))
            + "function Resolve-CodexShimLaunch {param($Exe) 'x'}\nfunction Set-CodexLaunchStartInfo {param($Psi,$Launch,$Argv)}\n"
            "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
            "  $TimeoutSec=$c[0]; $script:CodexShimDeadline=$null; $script:now=0.0; $script:bounded=" + ("$true" if declared else "$false") + "\n  "
            + _fake_time("".join(declared)) + "\n"
            "  $row=foreach($k in 0,1,2){\n"
            "    $script:answerMs=@($c[1],$c[2],100)[$k]; $script:holdMs=@($c[3],0,0)[$k]; $script:touched=0; $from=$script:now\n"
            "    if($k -eq 1 -and $c[4] -ge 0){$script:CodexShimDeadline=Get-CodexShimDeadline -Ms $c[4]}\n"
            "    $answer=Get-CodexCliVersion -CodexExe 'x'\n"
            "    ,@([int]($null -ne $answer),($script:now-$from),[int]($script:touched -gt 0)) }\n"
            "  ,@($row)\n}\n"
            "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
    for case, got in zip(cases, _run_fake_time(tmp_path, body, cases)):
        lane, first, second, hold, lane_left = case
        limit = min(10000, 250 * lane); spent = 0
        for k, (answered, took, touched) in enumerate(got):
            left = limit - spent
            if k and lane_left >= 0: left = min(left, lane_left if k == 1 else lane_left - got[1][1])
            need = (first + hold, second, 100)[k]
            # r26: an answer that takes all the time there is counts as late.
            want = [int(left > 0 and need < left), max(0, min(left, need)), int(left > 0)]
            assert [answered, took, touched] == want, (case, k, got)
            spent += took
        assert spent <= limit, (case, got)


def test_workstation_version_check_never_outlives_its_limit(tmp_path):
    marks = [0, 1, 999, 1000, 1001, 29999, 30000, 30001, 90000]
    cases = [[limit, a, h] for limit in (1, 30) for a in marks for h in marks]
    source = _ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion")
    assert "TimeoutSec" in source, "the version check has no limit"
    body = ("$script:bounded=$true\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(source)
            + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
            "  $script:now=0.0; $script:answerMs=$c[1]; $script:holdMs=$c[2]\n"
            "  $r=Get-CodexCmdVersion -Exe 'x' -TimeoutSec $c[0]; ,@($r.Version,[int][bool]$r.Unverified,$script:now)\n}\n"
            "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
    for (limit, answer, hold), got in zip(cases, _run_fake_time(tmp_path, body, cases)):
        in_time = answer + hold < limit * 1000  # r26: an answer that takes all the time there is counts as late
        assert got == ["1.0.0" if in_time else "", int(not in_time), min(answer + hold, limit * 1000)], (limit, answer, hold, got)


def _late_answers(limit):
    # Where the time goes: the start, the child, its open output, the read. Every total around the limit, in every split over two of them.
    # r27: also in halves of a millisecond.
    marks = [0, 1, limit // 2, limit - 1, limit - 0.5, limit, limit + 0.5, limit + 1, limit * 3]
    rows = {tuple(a if i == k else b if i == m else 0 for i in range(4)) for a in marks for b in (0, 0.5, 1, limit // 2, limit - limit // 2)
            for k in range(4) for m in range(4) if k != m}
    return sorted(rows)


def _late_answer_want(limit, start, answer, hold, read):
    # What the code does, not an exact limit: a wait takes whole milliseconds, and the time left is rounded up. With 0.5 ms left it can wait
    # 1 ms, so a check can end less than 1 ms after its limit. What it reads then is refused as late.
    took = start; reached = True
    for wait in (answer, hold):
        left = max(0, math.ceil(limit - took)); took += min(wait, left)
        if wait > left: reached = False; break
    if reached: took += read
    return reached and took < limit, took


def _launcher_probe_driver(per_case):
    launcher = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"
    declared = [l for l in launcher.read_text(encoding="utf-8").splitlines() if l.startswith("$CODEX_VERSION_PROBE = ")]
    assert len(declared) == 1
    return (_fake_time("".join(_ps_function(launcher, n) for n in ("Get-CodexShimDeadline", "Get-CodexCliVersion", "Get-CodexVersionProbeNote")))
            + "function Resolve-CodexShimLaunch {param($Exe) 'x'}\nfunction Set-CodexLaunchStartInfo {param($Psi,$Launch,$Argv)}\n$script:bounded=$true\n"
            "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
            "  $TimeoutSec=$c[0]; $script:CodexShimDeadline=$null; $script:now=0.0; $script:killed=$null\n  " + _fake_time(declared[0]) + "\n"
            + per_case + "}\n[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")


def test_codex_version_probe_drops_an_answer_that_is_read_too_late(tmp_path):
    # r26 (sol 1): after a start of 1251 ms both waits of 0 ms said "done", and a lane with 1250 ms took the version.
    cases = [[sec, *row] for sec in (5, 40, 900) for row in _late_answers(min(10000, sec * 250))]
    assert [5, 1251, 0, 0, 0] in cases
    body = _launcher_probe_driver("  $script:startMs=$c[1]; $script:answerMs=$c[2]; $script:holdMs=$c[3]; $script:readMs=$c[4]\n"
                                  "  $v=Get-CodexCliVersion -CodexExe 'x'; ,@([string]$v,$script:now,(Get-CodexVersionProbeNote))\n")
    for (sec, *row), got in zip(cases, _run_fake_time(tmp_path, body, cases)):
        limit = min(10000, sec * 250); in_time, took = _late_answer_want(limit, *row)
        assert got[:2] == ["1.0.0" if in_time else "", took], (sec, row, got)
        assert ("ran out of time (limit for all probes of this launch: %d ms)" % limit in got[2]) is not in_time, (sec, row, got)


def test_codex_version_probe_compares_its_limit_with_the_exact_time(tmp_path):
    # r27 (sol 1): the time left was cut to whole milliseconds, so an answer read at 1249.5 ms of 1250 ms was refused as late.
    # Whether an answer counts is decided on the exact time. The waits themselves are rounded up; see _late_answer_want.
    cases = [[5, *(at if i == k else 0 for i in range(4)), ""] for at in (1249.5, 1250, 1250.5) for k in range(4)] + [[5, 0, 0, 0, 0, "budget"]]
    body = _launcher_probe_driver("  $script:startMs=$c[1]; $script:answerMs=$c[2]; $script:holdMs=$c[3]; $script:readMs=$c[4]; $script:budget=$c[5]\n"
                                  "  function Resolve-CodexShimLaunch {param($Exe) if($script:budget){throw [TimeoutException]::new('launch-budget-exhausted')}; 'x'}\n"
                                  "  $v=Get-CodexCliVersion -CodexExe 'x'; ,@([string]$v,(Get-CodexVersionProbeNote))\n")
    late = "; a codex --version probe ran out of time (limit for all probes of this launch: 1250 ms)"
    # r35: a child that has ended has an exit code. At 1250.5 ms the one that takes all the time itself (k = 1) has not ended.
    ended = late + "; a codex --version probe ended with exit code 0, but its output was not read in time"
    assert _run_fake_time(tmp_path, body, cases) == [["1.0.0", ""]] * 4 + [["", ended]] * 5 + [["", late]] + [["", ended]] * 2 + [["", late]]


def test_workstation_version_check_drops_an_answer_that_is_read_too_late(tmp_path):
    # r26 (sol 2): the first wait got a fresh 30 s after a start of 250 ms, and an answer at 30.1 s was taken.
    cases = [[sec, *row] for sec in (1, 10, 30) for row in _late_answers(sec * 1000)] + [[30, 250, 29850, 0, 0]]
    body = ("$script:bounded=$true\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(_ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion"))
            + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
            "  $script:now=0.0; $script:startMs=$c[1]; $script:answerMs=$c[2]; $script:holdMs=$c[3]; $script:readMs=$c[4]\n"
            "  $r=Get-CodexCmdVersion -Exe 'codex.cmd' -TimeoutSec $c[0]; ,@($r.Version,$r.Unverified,$script:now)\n}\n"
            "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
    for (sec, *row), got in zip(cases, _run_fake_time(tmp_path, body, cases)):
        in_time, took = _late_answer_want(sec * 1000, *row)
        # r35 (sol 2): a child that has ended has an exit code, and the reason names it. What was read too late stands behind it.
        start, answer, hold, _ = row; left = max(0, math.ceil(sec * 1000 - start)); ended = answer <= left
        closed = ended and hold <= max(0, math.ceil(sec * 1000 - start - answer))
        late = "codex.cmd --version gave no answer within %d s" % sec + (" (exit code 0)" if ended else "") + (" codex-cli 1.0.0" if closed else "")
        assert got == ["1.0.0" if in_time else "", "" if in_time else late, took], (sec, row, got)


NOT_READ = "error text was not read in time"


def test_workstation_check_counts_no_answer_whose_error_text_was_not_read(tmp_path):
    # r28 (sol 1): exit 0, a warning, and the error stream open for 1500 ms: after its wait of 1000 ms Verify took the answer.
    cases = []
    for sec in (1, 10, 30):
        limit = sec * 1000
        for answer in (0, 1, limit - 1001, limit - 1000, limit - 999, limit - 1, limit, limit + 1):
            for hold in (0, 1, 999, 1000, 1001, 1500, limit - 1, limit, limit + 1):
                cases += [[sec, max(0, answer), hold, code, said, clean] for code in (0, 1) for said in ("", "warning") for clean in (True, False)]
    cases.append([30, 0, 1500, 0, "warning", True])
    body = ("$script:bounded=$true\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(_ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion"))
            + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
            "  $script:now=0.0; $script:answerMs=$c[1]; $script:errHoldMs=$c[2]; $script:exitCode=$c[3]; $script:errText=$c[4]\n"
            "  $r=Get-CodexCmdVersion -Exe 'x' -TimeoutSec $c[0] -NoStderr:$c[5]; ,@($r.Version,$r.Unverified,$script:now)\n}\n"
            "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
    for case, (version, why, took) in zip(cases, _run_fake_time(tmp_path, body, cases)):
        sec, answer, hold, code, said, clean = case; limit = sec * 1000
        # r35: the error text is asked for whenever the child has ended. Without -NoStderr an answer that was there in time stands, whatever
        # that wait brings; with it the answer needs an error stream that ended in time without text.
        ended = answer <= limit; wait = min(1000, max(0, limit - answer)) if ended else 0
        read = ended and hold <= wait; want_took = min(answer, limit) + (min(hold, wait) if ended else 0)
        good = ended and code == 0 and (want_took < limit and read and not said if clean else answer < limit)
        assert took == want_took and version == ("1.0.0" if good else "") and (why == "") is good, (case, version, why, took)
        if good: continue
        assert (NOT_READ in why) is (ended and not read), (case, why)
        assert ("(exit code %d)" % code in why) is ended, (case, why)
        if read and said: assert said in why, (case, why)


def test_workstation_check_names_the_unread_error_text_when_both_streams_stay_open(tmp_path):
    # r30 (sol 2): codex.cmd ended with exit code 1 and its child held both streams for 31 s. Verify only said that there was no answer.
    # The refusal and its time stay as they were; the reason changes only for a child that has ended.
    cases = [[30, 0, 31000, 31000, 1, ""], [10, 0, 31000, 31000, 1, ""]]  # sol's input
    cases += [[sec, answer, out, err, code, said] for sec in (1, 10, 30) for limit in (sec * 1000,) for answer in (0, 1, limit - 1, limit, limit + 1)
             for out in (0, 1, limit - 1, limit, limit + 1, 31000) for err in (0, 1, 999, 1000, 1001, limit - 1, limit, limit + 1, 31000)
             for code in (0, 1) for said in ("", "Error: spawn codex.exe EACCES")]
    assert [10, 0, 31000, 31000, 1, ""] in cases and [30, 0, 31000, 31000, 1, ""] in cases
    cases.append([30, 0, 31000, 0, 0, ""])  # r35 (sol 2): the reason was "gave no answer within 30 s", without the exit code
    body = ("$script:bounded=$true\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(_ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion"))
            + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
            "  $script:now=0.0; $script:answerMs=$c[1]; $script:holdMs=$c[2]; $script:errHoldMs=$c[3]; $script:exitCode=$c[4]; $script:errText=$c[5]; $script:killed=$null\n"
            "  $r=Get-CodexCmdVersion -Exe 'codex.cmd' -TimeoutSec $c[0]; ,@($r.Version,$r.Unverified,$script:now,[int][bool]$script:killed)\n}\n"
            "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
    for case, (version, why, took, killed) in zip(cases, _run_fake_time(tmp_path, body, cases)):
        sec, answer, hold, err, code, said = case; limit = sec * 1000
        ended = answer <= limit; closed = ended and answer + hold <= limit; at = min(limit, answer + hold)
        assert killed == int(not closed), (case, killed)
        if closed: continue  # the output ended in time: the rows above
        none = "codex.cmd --version gave no answer within %d s" % sec
        read = err <= at - answer
        # r33, r35: the exit code of a child that has ended is named, also 0 and also when the error text is empty.
        text = (" (exit code %d) %s" % (code, said if read else "[its %s]" % NOT_READ)).rstrip() if ended else ""
        assert [version, why, took] == ["", none + text, at], (case, why)


def test_workstation_check_starts_nothing_when_the_file_check_returns_too_late(tmp_path):
    # r28 (sol 3): the check for the file came back at 10001 ms of 10000 ms, and the version child was started all the same.
    cases = [[sec, at, there] for sec in (1, 10, 30) for at in (0, 1, sec * 500, sec * 1000 - 1, sec * 1000, sec * 1000 + 1, sec * 3000) for there in (True, False)]
    assert [10, 10001, True] in cases
    body = ("$script:bounded=$true\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(_ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion"))
            + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
            "  $script:now=0.0; $script:checkMs=$c[1]; $script:there=$c[2]; $script:started=0\n"
            "  $r=Get-CodexCmdVersion -Exe 'codex.cmd' -TimeoutSec $c[0]; ,@($r.Version,$r.Unverified,$script:started)\n}\n"
            "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
    for (sec, at, there), got in zip(cases, _run_fake_time(tmp_path, body, cases)):
        late = "codex.cmd --version was not started: the check for the file did not return within %d s" % sec
        want = ["", late, 0] if at >= sec * 1000 else ["1.0.0", "", 1] if there else ["", "", 0]
        assert got == want, (sec, at, there, got)


def _error_stays_open(folder, name, out, err, code):
    # A script that says `out` and `err`, ends with `code` and leaves a process that holds only its error stream open for 8 s.
    script = folder / name
    script.write_text("import subprocess, sys\nsys.stdout.write(%r); sys.stdout.flush(); sys.stderr.write(%r); sys.stderr.flush()\n"
                      "subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(8)'], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=sys.stderr)\n"
                      "sys.exit(%d)\n" % (out, err, code), encoding="utf-8")
    return script


def test_workstation_reports_an_error_text_that_stays_open(tmp_path):
    # The same with real processes: the resolver behind Verify, and a codex.cmd that fails under Packages.
    answer = _error_stays_open(tmp_path, "resolver.py", '{"ok": true, "tier": "sol", "resolvedModel": "gpt-6.2-sol"}', "warning", 0)
    failing = _error_stays_open(tmp_path, "fails.py", "", "Error: spawn codex.exe EACCES", 1)
    exe = tmp_path / "codex-pin" / "2.0.0" / "node_modules" / ".bin" / "codex.cmd"; exe.parent.mkdir(parents=True)
    exe.write_text(f'@echo off\r\n"{sys.executable}" "{failing}"\r\nexit /b 1\r\n', encoding="ascii")
    driver = tmp_path / "driver.ps1"
    driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n" + _packages_pin_lines() + _setup_pin_code()
                      + _ps_function(SETUP_SCRIPT, "Get-CodexLaneModels").replace("foreach ($tier in 'sol', 'luna', 'terra', 'astra')", "foreach ($tier in @('sol'))")
                      + "$m=Get-CodexLaneModels -Python $args[1] -Resolver $args[2]; \"MODEL [$($m['sol'].Version)] $($m['sol'].Unverified)\"\n", encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path), sys.executable, str(answer)], text=True, capture_output=True, timeout=90)
    assert r.returncode == 0, (r.stdout, r.stderr)
    model = next(l for l in r.stdout.splitlines() if l.startswith("MODEL "))
    assert model.startswith("MODEL [] ") and "(exit code 0)" in model and NOT_READ in model, r.stdout
    lines = [l for l in r.stdout.splitlines() if l.startswith("LOG ")]
    assert "NPM" not in r.stdout and len(lines) == 2 and all("NOT VERIFIED" in l and "(exit code 1)" in l and NOT_READ in l for l in lines), r.stdout


def test_version_check_takes_the_answer_while_the_error_stream_stays_open(tmp_path):
    # r35 (sol 1): the child has ended and named its version; a process that it started holds its error stream for 8 s.
    says = _error_stays_open(tmp_path, "says.py", "codex-cli 2.0.0\n", "npm warn config\n", 0)
    exe = tmp_path / "codex-pin" / "2.0.0" / "node_modules" / ".bin" / "codex.cmd"; exe.parent.mkdir(parents=True)
    exe.write_text(f'@echo off\r\n"{PWSH}" -NoProfile -NonInteractive -File "{tmp_path / "says.ps1"}" %*\r\n', encoding="ascii")
    (tmp_path / "says.ps1").write_text(f"& '{sys.executable}' '{says}'; exit $LASTEXITCODE\n", encoding="ascii")
    (tmp_path / "pin.json").write_text(json.dumps(GOOD_PIN), encoding="utf-8")
    state, runs, installed, line, detail = _lane_and_verify(tmp_path, [[str(tmp_path / "pin.json"), str(tmp_path / "codex-pin"), "", ""]] * 2)[0]
    assert state == "PINNED" and runs and "named 2.0.0, but its " + NOT_READ in detail, (state, detail)
    assert installed and "codex.cmd reported 2.0.0 in " in line and "[its %s]" % NOT_READ in line, line
    driver = tmp_path / "packages.ps1"; driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n" + _packages_pin_lines(), encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path)], text=True, capture_output=True, timeout=60)
    assert r.returncode == 0 and "NPM" not in r.stdout, (r.stdout, r.stderr)
    assert "LOG present: codex pin 2.0.0 [its %s]" % NOT_READ in r.stdout and "LOG codex lane pin 2.0.0 : True [its %s]" % NOT_READ in r.stdout, r.stdout


def test_codex_version_probe_names_the_exit_code_and_leaves_the_next_probe_its_time(tmp_path):
    # r28 (sol 2): a version child that ended with exit code 1 left no word about it. Its error text is read after the probes, so
    # the next probe has exactly the time it had before, however long the error stream stays open.
    cases = [[sec, first, hold, said, code, second] for sec in (5, 40) for limit in (min(10000, sec * 250),)
             for first in (0, 1, limit - 250, limit - 1) for hold in (0, 1, 249, 250, 251, 1500, limit * 3) for said in ("", "Error: spawn codex.exe EACCES")
             for code in (1, 7) for second in (0, 1, 249, 250, 251, limit)]
    body = _launcher_probe_driver("  $script:answerMs=$c[1]; $script:errHoldMs=$c[2]; $script:errText=$c[3]; $script:exitCode=$c[4]\n"
                                  "  $a=Get-CodexCliVersion -CodexExe 'x'; $script:answerMs=$c[5]; $script:errHoldMs=0; $script:errText=''; $script:exitCode=0\n"
                                  "  $b=Get-CodexCliVersion -CodexExe 'x'; $at=$script:now; $n=Get-CodexVersionProbeNote; $end=$script:now\n"
                                  "  ,@([string]$a,[string]$b,$at,$n,$end,((Get-CodexVersionProbeNote) -ceq $n),($script:now-$end))\n")
    for case, got in zip(cases, _run_fake_time(tmp_path, body, cases)):
        sec, first, hold, said, code, second = case; limit = min(10000, sec * 250)
        at = min(limit, first + second)
        assert got[:3] == ["", "1.0.0" if first + second < limit else "", at], (case, got)
        read = max(0, first + hold - at) <= min(250, limit - at)
        text = (": " + said if said else "") if read else ": its " + NOT_READ
        assert "; a codex --version probe ended with exit code %d%s" % (code, text) == got[3][-len("; a codex --version probe ended with exit code %d%s" % (code, text)):], (case, got)
        assert got[4] <= limit and got[5:] == [True, 0], (case, got)


def test_codex_version_probe_note_never_waits_past_the_deadline_of_the_lane(tmp_path):
    # r31 (sol 1): a lane of 5 s with 99 ms left waited 250 ms for the error text of a failed check. left: what the lane has after the
    # check, and then the wait is 0; None: its clock does not run yet, and the wait is the lesser of 250 ms and what is left for all checks.
    cases = [[5, 101, 1000, 99]]  # sol's input: the lane is at 4901 ms of 5000 ms
    cases += [[sec, first, hold, left] for sec in (5, 40) for limit in (min(10000, sec * 250),) for first in (0, 1, 101, limit - 250, limit - 99, limit - 1)
             for hold in (0, 1, 98, 99, 100, 249, 250, 251, 1000, limit * 3) for left in (None, 0, 0.5, 1, 98, 99, 99.5, 100, 249, 250, 251, 5000)
             if first or left != 0]
    assert [5, 101, 1000, 99] in cases  # the lane is at 4901 ms of 5000 ms
    body = _launcher_probe_driver("  $script:answerMs=$c[1]; $script:errHoldMs=$c[2]; $script:errText='EACCES'; $script:exitCode=1\n"
                                  "  if($null -ne $c[3]){$script:CodexShimDeadline=Get-CodexShimDeadline -Ms ($c[1]+$c[3])}\n"
                                  "  $v=Get-CodexCliVersion -CodexExe 'x'; $at=$script:now; $n=Get-CodexVersionProbeNote; ,@([string]$v,$at,($script:now-$at),$n)\n")
    for case, got in zip(cases, _run_fake_time(tmp_path, body, cases)):
        sec, first, hold, left = case; limit = min(10000, sec * 250)
        most = min(250, limit - first) if left is None else 0
        assert got[:3] == ["", first, min(hold, most)], (case, got)
        assert "ended with exit code 1: " + ("EACCES" if hold <= most else "its " + NOT_READ) in got[3], (case, got)


def _version_answer(text):
    # The rule of a version answer, word by word: codex-cli stands in the text once, as the first word of a line, and one version follows it there.
    if len(text) > 4096 or text.lower().count("codex-cli") != 1: return ""
    line = next(l for l in re.split(r"[\r\n]", text) if "codex-cli" in l.lower()); words = line.split()
    if line[0].isspace() or len(words) != 2 or words[0].lower() != "codex-cli": return ""
    version = words[1]; core, dash, rest = version.partition("-"); digits = set("0123456789")
    good = len(core.split(".")) == 3 and all(n and set(n) <= digits for n in core.split("."))
    return version if good and (not dash or rest and all(c == "." or c.isascii() and c.isalnum() for c in rest)) else ""


def _version_answers():
    lines = ["codex-cli 1.0.0"] * 6 + ["codex-cli 0.160.1", "codex-cli 1.0.0-alpha.3", "codex-cli  1.0.0 \t", "codex-cli unknown", "codex-cli", "codex-cli v1.0.0", "codex-cli 1.0", "codex-cli 1.0.0.0",
                                       "codex-cli 1.0.0-", "codex-cli 1.0.0-a_b", "codex-cli 1.0.0 (abc)", "codex-cli 1.0.0 codex-cli 0.160.1", " codex-cli 0.160.1", "\tcodex-cli", "CODEX-CLI 0.160.1",
                                       "npm warn old", "npm warn old", "", "", "codex-clip 2.0.0", "codex-cli: news", "see codex-cli 3.0.0", "\x1b[0mcodex-cli 0.160.1", "1.0.0", "error"]
    rng = random.Random(33)
    made = [rng.choice(["\n", "\n", "\r\n", "\r\n", "\r", "\v"]).join(rng.choice(lines) for _ in range(rng.choice([1, 2, 2, 3, 4]))) + rng.choice(["", "\n", "\r\n", "\n\n"]) for _ in range(1500)]
    long = [("x" * n + "\ncodex-cli 1.0.0\n", "codex-cli 1.0.0\n" + "x\n" * (n // 2)) for n in (4078, 4079, 4080, 4081, 9000)]
    # The fourth text is the adversary's input: the second version follows a bare carriage return.
    return ["codex-cli 0.168.0\n", "codex-cli 0.168.0\ncodex-cli 0.160.1\n", "codex-cli unknown\n",
            "codex-cli 0.168.0\nbanner\rcodex-cli 0.160.1\n"] + [t for pair in long for t in pair] + made


@pytest.mark.parametrize("reader", ["lane", "workstation"])
def test_version_check_takes_only_an_answer_that_names_one_version(tmp_path, reader):
    # r33 (sol 1): both readers took the first of two versions, and Verify's and Packages' reader took the word "unknown" for a version.
    texts = _version_answers(); wants = [_version_answer(t) for t in texts]
    assert wants[:4] == ["0.168.0", "", "", ""] and 150 < sum(map(bool, wants)) < 1300, sum(map(bool, wants))
    if reader == "lane":
        body = _launcher_probe_driver("  $script:outText=$c[1]; $v=Get-CodexCliVersion -CodexExe 'x'; ,@([string]$v,(Get-CodexVersionProbeNote))\n")
        why = "; a codex --version probe ended with exit code 0 and no single version%s"; gap = ": "
    else:
        body = ("$script:bounded=$true\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(_ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion"))
                + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
                "  $script:outText=$c[1]; $r=Get-CodexCmdVersion -Exe 'codex.cmd' -TimeoutSec $c[0]; ,@($r.Version,$r.Unverified)\n}\n"
                "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
        why = "codex.cmd --version gave no usable answer (exit code 0)%s"; gap = " "
    for text, want, got in zip(texts, wants, _run_fake_time(tmp_path, body, [[30, t] for t in texts])):
        said = " ".join(text[:4096].split())[:300].rstrip()
        assert [got[0], got[1].rstrip()] == [want, "" if want else why % (gap + said if said else "")], (text[:200], want, got)


def _named_versions(text):
    # A line of the error text names a version when it would be an answer by itself. Of a long text only the whole lines in the first 65536 characters count.
    if len(text) > 65536: text = text[:max(text.rfind("\n", 0, 65536), text.rfind("\r", 0, 65536)) + 1]
    return [v for v in map(_version_answer, re.split(r"[\r\n]", text)) if v]


def _two_stream_answer(out, err):
    # -> (the version that counts or "", what the reason says about the two texts). `out` names one version by the rule above.
    version = _version_answer(out); named = _named_versions(err); assert version
    if not named or named == [version]: return version, ""
    other = named[0] if named[0] != version else named[1]
    return "", "gave an ambiguous answer (exit code 0): %s in its output and %s in its error text" % (version, "more than once" if other == version else other)


def _two_stream_driver(reader, per_case):
    # Each case is [seconds, stdout, stderr, ...]. -> [version, the whole reason or note, the time when the check ended]
    texts = "  $script:outText=$c[1]; $script:errText=$c[2]; " + per_case + "\n"
    if reader == "lane":
        return _launcher_probe_driver(texts + "  $v=Get-CodexCliVersion -CodexExe 'x'; $at=$script:now; ,@([string]$v,(Get-CodexVersionProbeNote),$at)\n")
    return ("$script:bounded=$true\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(_ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion"))
            + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n  $script:now=0.0\n" + texts +
            "  $r=Get-CodexCmdVersion -Exe 'codex.cmd' -TimeoutSec $c[0]; ,@($r.Version,\"$($r.Unverified)$(($r | Select-Object Note).Note)\",$script:now)\n}\n"
            "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")


ASKED = {"lane": "; a codex --version probe ", "workstation": "codex.cmd --version "}


@pytest.mark.parametrize("reader", ["lane", "workstation"])
def test_version_check_refuses_two_streams_that_name_two_versions(tmp_path, reader):
    # r35 (sol 1): exit code 0, codex-cli 0.168.0 on stdout and codex-cli 0.160.1 on stderr. Both readers took 0.168.0.
    new, old = "codex-cli 0.168.0\n", "codex-cli 0.160.1\n"
    refused = [(new, old), (old, new), (new, "x" * 5000 + "\n" + old), (new, new + old), (new, new + new), (new, "npm warn config\r\n" + old), (new, "codex-cli 0.168.0-alpha.3\n"),
               ("codex-cli 1.0.0-alpha\n", "codex-cli 1.0.0-alpha..2\n"), (new, old + "x" * 70000), (new, "x" * 65517 + "\n" + old + "x")]
    # A warning that talks about a version is no answer: a lane must not lose its pin for "an update is available".
    taken = [(new, "npm warn codex-cli 0.160.1 is old\n"), (new, "codex-cli 0.169.0 is available\n"), (new, "codex-cli 0.160.1.4\n"), (new, "codex-cli v0.160.1\n"),
             ("codex-cli 0.168.10\n", "x" * 65518 + "\ncodex-cli 0.168.10"), (new, "x" * 65519 + "\n" + old), (new, "x" * 70000 + "\n" + old),
             ("codex-cli 1.0.0\n", "component libcodex-cli 2.0.0\n"), ("codex-cli 1.0.0-alpha\n", "codex-cli 1.0.0-alpha\n"), (new, ""), (new, "npm warn config\n"), (old, "npm warn config\n"), (new, new), (old, old), (new, "x" * 5000), (new, "x" * 5000 + "\n" + new), (new, "node 22.1.0\n"), (new, "codex-cli unknown\n")]
    lines = ["codex-cli 0.168.0"] * 4 + ["codex-cli 0.160.1", "codex-cli 0.168.0-alpha.3", "codex-cli 0.168.0-alpha.3.", "codex-cli 0.168.0.1", "CODEX-CLI 0.160.1", "Codex-Cli v0.168.0", "npm warn codex-cli 0.160.1 is old",
                                         "npm warn codex-cli 0.168.0, see codex-cli.", "codex-cli 0.168.0 and codex-cli 0.168.1", "codex-cli  \t0.168.0)", "codex-cli unknown", "codex-cli", "codex-cli0.160.1", "codex-cli 0.160", "libcodex-cli 0.160.1", " codex-cli 0.160.1", "codex-cli 0.168.0-alpha..3", "\x1b[1;31mcodex-cli 0.168.0", "codex-cli 0.168.0 \t"]
    lines += ["node 22.1.0", "0.160.1", "", "", "warning: config", "warning: config", "warning: config"]
    rng = random.Random(35)
    made = [(rng.choice([new, old, "codex-cli 0.168.0-alpha.3\r\n", "note\r\ncodex-cli  0.168.0 \r\n"]),
             rng.choice(["\n", "\r\n", "\r"]).join(rng.choice(lines) for _ in range(rng.choice([1, 1, 2, 3]))) + rng.choice(["", "\n", "\r\n"])) for _ in range(1500)]
    refused.append((new, "x" * 65518 + "\n" + old[:-1])); assert len(refused[-1][1]) == 65536  # the last version that is searched
    pairs = refused + taken + made; wants = [_two_stream_answer(*p) for p in pairs]
    assert not any(v for v, _ in wants[:len(refused)]) and all(v for v, _ in wants[len(refused):len(refused) + len(taken)])
    assert 300 < sum(bool(v) for v, _ in wants) < 1200, sum(bool(v) for v, _ in wants)
    for pair, (version, why), got in zip(pairs, wants, _run_fake_time(tmp_path, _two_stream_driver(reader, ""), [[30, *p] for p in pairs])):
        cut = (ASKED[reader] + "named %s, but its error text was searched only up to character 65536" % version if reader == "lane"
               else " [its error text was searched only up to character 65536]") if version and len(pair[1]) > 65536 else ""
        assert got == [version, ASKED[reader] + why if why else cut, 0], (pair, version, why, got)


@pytest.mark.parametrize("reader", ["lane", "workstation"])
def test_version_check_waits_for_the_error_text_only_inside_its_limit(tmp_path, reader):
    # r35 (sol 1): something that the child started can hold stderr open. The answer on stdout stands then, the wait ends inside the limit
    # (the launcher waits at most 250 ms), and the text says that the error text was not read. lane: what the lane itself has left, or null.
    most = 250 if reader == "lane" else 1000; cases = []
    for sec in (5, 40) if reader == "lane" else (1, 10, 30):
        limit = min(10000, sec * 250) if reader == "lane" else sec * 1000
        for lane in (None, 99, limit + 5) if reader == "lane" else (None,):
            end = limit if lane is None else min(limit, lane)
            for first in sorted({0, 1, end // 2, *(max(0, end - k) for k in (most + 1, most, most - 1, 1, 0)), end + 1}):
                for hold in (0, 1, max(0, end - first - 1), max(0, end - first)):
                    for err in sorted({0, 1, *(hold + k for k in (0, 1, most - 1, most, most + 1)), *(max(0, end - first + k) for k in (-1, 0, 1)), 31000}):
                        cases += [[sec, "codex-cli 1.0.0\n", said, first, hold, err, lane] for said in ("", "codex-cli 1.0.0\n", "codex-cli 0.9.0\n")]
    body = _two_stream_driver(reader, "$script:answerMs=$c[3]; $script:holdMs=$c[4]; $script:errHoldMs=$c[5]" +
                              ("; if($null -ne $c[6]){$script:CodexShimDeadline=Get-CodexShimDeadline -Ms $c[6]}" if reader == "lane" else ""))
    stood = 0
    for case, (version, why, took) in zip(cases, _run_fake_time(tmp_path, body, cases)):
        sec, _, said, first, hold, err, lane = case; limit = min(10000, sec * 250) if reader == "lane" else sec * 1000
        end = limit if lane is None else min(limit, lane); at = first + hold
        assert took <= end, (case, took)
        if at >= end: assert version == "" and "ambiguous" not in why, (case, version, why); continue
        wait = min(most, end - at); left = max(0, err - hold); read = left <= wait
        assert took == at + min(left, wait), (case, took)
        if read and "0.9.0" in said: want = ["", ASKED[reader] + "gave an ambiguous answer (exit code 0): 1.0.0 in its output and 0.9.0 in its error text"]
        elif read: want = ["1.0.0", ""]
        else: want = ["1.0.0", ASKED[reader] + "named 1.0.0, but its error text was not read in time" if reader == "lane" else " [its error text was not read in time]"]; stood += 1
        assert [version, why] == want, (case, version, why)
    assert stood > 100, stood


@pytest.mark.parametrize("reader", ["lane", "workstation"])
def test_version_check_keeps_an_answer_whose_error_text_cannot_be_read(tmp_path, reader):
    got = _run_fake_time(tmp_path, _two_stream_driver(reader, "$script:fault='stderr'"), [[30, "codex-cli 1.0.0\n", said] for said in ("", "codex-cli 0.9.0\n")])
    assert got == [["1.0.0", ASKED[reader] + "named 1.0.0, but its error text could not be read: error-text-was-lost" if reader == "lane"
                    else " [its error text could not be read: error-text-was-lost]", 0]] * 2, got


@pytest.mark.parametrize("stream", ["error", "output", "error-behind-an-answer"])
@pytest.mark.parametrize("reader", ["lane", "workstation"])
def test_version_check_formats_only_the_start_of_a_long_text(tmp_path, reader, stream):
    # r33 (sol 3): a lane with 99 ms left had 15 MiB of error text ready, and the launcher formatted all of it before it cut it to 300 characters.
    # The text is there, so no fake clock moves: this reads the real time, against one pass over a quarter of that text in the same process.
    units = {"words": "ab ", "lines": "x\n", "solid": "x", "blank": " "}; sizes = [3932160, 7864320, 15728640]
    cases = [[5, "ab ", sizes[0], True]] + [[5, unit, size, False] for unit in units.values() for size in sizes]
    # A failed check with a long error text, or one that ended well with a long output that names no version.
    # r35: or a good answer with a long error text. Searching all of 15728640 characters for another version took more than 1 s.
    code = 1 if stream == "error" else 0; after = {"error": "codex-cli 1.0.0"}.get(stream, "")
    # The text ends with EACCES: a word that far behind the cut is not in the reason, also when only blanks stand before it.
    each = ("  $long=[Text.StringBuilder]::new().Insert(0,$c[1],[int]($c[2]/$c[1].Length)).ToString()+'EACCES'\n"
            "  $script:exitCode=" + str(code) + ("; $script:outText=$long\n" if stream == "output" else "; $script:errText=$long\n") +
            "  $said=''; $took=foreach($k in 1,2,3){\n"
            "    if($c[3]){ $w=[Diagnostics.Stopwatch]::StartNew(); [void]($long -replace '\\s+',' ') }\n"
            "    else { %s }\n"
            "    $w.Elapsed.TotalMilliseconds }\n"
            "  ,@(($took | Measure-Object -Minimum).Minimum,$said)\n")
    if reader == "lane":
        body = _launcher_probe_driver(each % ("$CODEX_VERSION_PROBE.Faults=@(); $script:CodexShimDeadline=$null; $script:CodexShimDeadline=Get-CodexShimDeadline -Ms 99; "
                                              "$w=[Diagnostics.Stopwatch]::StartNew(); [void](Get-CodexCliVersion -CodexExe 'x'); $said=Get-CodexVersionProbeNote"))
        why = "; a codex --version probe ended with exit code " + ("0 and no single version" if code == 0 else "1"); gap = ": "; after = ""
    else:
        body = ("$script:bounded=$true\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(_ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion"))
                + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
                + each % "$w=[Diagnostics.Stopwatch]::StartNew(); $r=Get-CodexCmdVersion -Exe 'codex.cmd' -TimeoutSec 5; $said=\"$($r.Unverified)$(($r | Select-Object Note).Note)\""
                + "}\n[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
        why = "codex.cmd --version gave no usable answer (exit code %d)" % code; gap = " "
    (one_pass, _), *got = _run_fake_time(tmp_path, body, cases)
    for (_, unit, size, _), (took, said) in zip(cases[1:], got):
        start = (unit * 4096)[:4096]
        if not start.strip() and reader == "workstation" and stream == "error": start = "[its error text starts with 4096 blank characters]"
        text = " ".join((start + " " + after).split())[:300].rstrip()
        want = why + (gap + text if text else "")
        if stream == "error-behind-an-answer":
            want = ASKED[reader] + "named 1.0.0, but its error text was searched only up to character 65536" if reader == "lane" else " [its error text was searched only up to character 65536]"
        assert said.rstrip() == want, (unit, size, said)
        assert took < one_pass / 2, (unit, size, took, one_pass)


@pytest.mark.parametrize("stream", ["stdout", "stderr"])
def test_workstation_check_keeps_the_exit_code_when_a_stream_cannot_be_read(tmp_path, stream):
    # r33 (sol 5): codex.cmd ended with exit code 1, its output stayed open, and the read of its error text failed: the exit code was lost.
    cases = [[30, 0, 31000, 1, False]]  # sol's input
    cases += [[sec, answer, hold, code, clean] for sec in (1, 10, 30) for limit in (sec * 1000,) for answer in (0, 1, limit - 1, limit, limit + 1)
              for hold in (0, 1, 999, limit - 1, limit, 31000) for code in (0, 1, 7) for clean in (True, False)]
    body = ("$script:bounded=$true; $script:fault='" + stream + "'\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(_ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion"))
            + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
            "  $script:now=0.0; $script:answerMs=$c[1]; $script:holdMs=$c[2]; $script:exitCode=$c[3]\n"
            "  $r=Get-CodexCmdVersion -Exe 'codex.cmd' -TimeoutSec $c[0] -NoStderr:$c[4]; ,@($r.Version,$r.Unverified)\n}\n"
            "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
    for case, (version, why) in zip(cases, _run_fake_time(tmp_path, body, cases)):
        sec, answer, hold, code, clean = case; limit = sec * 1000; closed = answer + hold <= limit; late = "codex.cmd --version gave no answer within %d s" % sec
        lost = " (exit code %d) [its error text could not be read: error-text-was-lost]" % code + (" codex-cli 1.0.0" if closed else "")
        if answer > limit: want = ["", late]
        elif stream == "stdout": want = ["", "codex.cmd --version could not be started or read (exit code %d): output-was-lost" % code]
        elif closed and code == 0 and not clean: want = ["1.0.0", ""] if answer + hold < limit else ["", late + lost]
        else: want = ["", ("codex.cmd --version gave no usable answer" if answer + hold < limit else late) + lost]
        assert [version, why] == want, (case, version, why)


@pytest.mark.parametrize("previous", [False, True])
def test_codex_lane_receipt_names_the_exit_code_of_a_pinned_codex_that_fails(fixture_tree, previous):
    cmd, env, receipt, old = _previous_pin_case(fixture_tree, _previous_entry(), current_exe=True, previous_exe=previous)
    child = fixture_tree["root"] / "pinned-child.ps1"
    child.write_text("if($args.Count -ge 1 -and $args[0] -eq '--version'){[Console]::Error.WriteLine('Error: spawn codex.exe EACCES'); exit 1}\n" + child.read_text(encoding="ascii"), encoding="ascii")
    r, q = _run_pin_case(cmd, env, receipt)
    assert r.returncode == 0, (r.stdout, r.stderr)
    stamp = q["codexExe"]
    assert stamp["pinState"] == ("PINNED_PREVIOUS" if previous else "PIN_VERSION_MISMATCH") and stamp["path"] == str(old if previous else fixture_tree["shim"]), stamp
    assert "a codex --version probe ended with exit code 1: Error: spawn codex.exe EACCES" in stamp["detail"], stamp


def test_codex_version_probe_names_an_exit_code_of_zero_when_its_output_is_not_read(tmp_path):
    # r35: a child that ended with exit code 0 in time, and an output that stays open past the limit, comes too late or cannot be read.
    cases = [[5, 20, 1240, ""], [5, 20, 0, "stdout"]]
    cases += [[sec, first, hold, fault] for sec in (5, 40) for limit in (min(10000, sec * 250),) for first in (0, 1, limit - 1, limit, limit + 1)
              for hold in (0, 1, limit - first - 1, limit - first, limit - first + 1, 31000) if hold >= 0 for fault in ("", "stdout")]
    body = _launcher_probe_driver("  $script:answerMs=$c[1]; $script:holdMs=$c[2]; $script:fault=$c[3]\n"
                                  "  $v=Get-CodexCliVersion -CodexExe 'x'; ,@([string]$v,(Get-CodexVersionProbeNote))\n")
    for case, (version, note) in zip(cases, _run_fake_time(tmp_path, body, cases)):
        sec, first, hold, fault = case; limit = min(10000, sec * 250); ended = first <= limit; good = ended and not fault and first + hold < limit
        assert version == ("1.0.0" if good else "") and (note == "") is good, (case, version, note)
        why = "" if good or not ended else "failed (exit code 0): output-was-lost" if fault else "ended with exit code 0, but its output was not read in time"
        assert ("exit code 0" in note) is bool(why) and why in note, (case, note)


@pytest.mark.parametrize("answer,code,reason", [({"ok": True, "tier": "sol", "resolvedModel": "gpt-6.2-sol"}, 7, "no error text (exit code 7)"),
                                                ({"ok": False, "tier": "sol", "error": "no-tier-match:sol"}, 7, "no-tier-match:sol (exit code 7)"),
                                                ({"ok": False, "tier": "sol", "error": "no-tier-match:sol"}, 0, "no-tier-match:sol (exit code 0)")])
def test_codex_lane_names_the_exit_code_of_a_resolver_that_fails(fixture_tree, answer, code, reason):
    # r28 (sol 2): a good answer with exit code 7 and no error text was refused with the reason "unknown".
    cmd, env, receipt = prepare(fixture_tree, "normal", lane="sol")
    (fixture_tree["root"] / "resolve-codex-tier.py").write_text("import sys\nprint(%r)\nsys.exit(%d)\n" % (json.dumps(answer), code), encoding="utf-8")
    r = run_lane(cmd, env)
    assert r.returncode != 0, (r.stdout, r.stderr)
    q = json.loads(receipt.read_text(encoding="utf-8"))
    assert q["state"] == "failed" and q["resolvedModel"] == "unknown"
    assert "codex-tier-resolution-failed: tier 'sol' did not resolve: " + reason in q["failure"], q["failure"]


def test_workstation_texts_promise_nothing_for_a_lane():
    # r28 (hub ruling): Verify says what it measured; the launcher decides again for each lane.
    # r31 (sol 3): which install a lane uses also depends on what each install reports, not only on which one is there.
    for path in (SETUP_SCRIPT, ROOT / "tools" / "workstation" / "README.md", ROOT / "docs" / "lane-containment.md"):
        text = re.sub(r"[\s#]+", " ", path.read_text(encoding="utf-8")).lower()
        for promise in ("keeps using it", "a host that has only", "lanes use only the version", "never looser", "as in a lane", "as a lane reads", "limit of a lane", "the most a lane waits", "runs on the pin", "not used by [", "lanes do not use it", "lanes use the global codex"):
            assert promise not in text, (path.name, promise)


# r26 (sol 4): what goes wrong in the check itself, and what must be read about it afterwards. never: the child does not answer in time.
CHECK_FAULTS = {"start": ["start-was-denied"], "open": ["output-was-not-opened"], "open+kill": ["output-was-not-opened", "kill-was-denied"],
                "never+kill": ["kill-was-denied"]}


@pytest.mark.parametrize("fault", sorted(CHECK_FAULTS))
def test_codex_version_probe_that_fails_says_why_in_the_receipt(tmp_path, fault):
    body = _launcher_probe_driver("  $script:fault=$c[1]; $script:answerMs=$c[2]\n"
                                  "  $v=Get-CodexCliVersion -CodexExe 'x'; ,@([string]$v,(Get-CodexVersionProbeNote),[int][bool]$script:killed)\n")
    healthy, (version, note, killed) = _run_fake_time(tmp_path, body, [[40, "", 0], [40, fault, 99999 if "never" in fault else 0]])
    assert healthy == ["1.0.0", "", 0], healthy
    assert version == "" and all(text in note for text in CHECK_FAULTS[fault]), note
    assert ("ran out of time" in note) is ("never" in fault), note
    assert killed == int(fault != "start"), "a child that was started and not seen to end is ended"


@pytest.mark.parametrize("fault", sorted(CHECK_FAULTS))
def test_workstation_check_that_fails_is_not_a_missing_install(tmp_path, fault):
    (tmp_path / "codex-pin.json").write_text(json.dumps(GOOD_PIN), encoding="utf-8")
    body = _fake_time(_packages_pin_lines() + _setup_pin_code()) + _report_call("(Join-Path $MlvTmp 'codex-pin.json')", "$MlvTmp")
    driver = tmp_path / "driver.ps1"
    driver.write_text(FAKE_TIME_PS1 + "$script:bounded=$true; $script:fault='%s'; $script:answerMs=%d\n" % (fault, 99999 if "never" in fault else 0)
                      + body + "\"REPORT $($r.Installed) $($r.Line)\"\n", encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path)], text=True, capture_output=True, timeout=60)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert "NPM" not in r.stdout, "nothing may be installed over a codex that could not be checked: " + r.stdout
    lines = [l for l in r.stdout.splitlines() if l.startswith(("LOG codex pin 2.0.0 NOT VERIFIED", "LOG codex lane pin 2.0.0 : NOT VERIFIED", "REPORT False "))]
    assert len(lines) == 3 and all(text in l and "NOT VERIFIED" in l for l in lines for text in CHECK_FAULTS[fault]), r.stdout


def test_codex_pin_promoter_records_a_kill_that_failed_when_the_child_ended_by_itself(tmp_path):
    # r26 (sol 4): Get-ExeVersion returns no run, so the text of the failed kill was gone.
    code = _ps_function(PROMOTER, "Invoke-Bounded")
    recorders = "".join(re.search(r"(?ms)^function %s\(.*?^\}\n" % n, PROMOTER.read_text(encoding="utf-8")).group(0) for n in ("Get-Tail", "Add-Step"))
    assert code.count("$p.Kill($true)") == 1
    driver = tmp_path / "driver.ps1"
    driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest; $CLEANUP_BUDGET_SEC=60\n"
                      "$evidence=@{steps=[System.Collections.Generic.List[object]]::new()}\n"
                      + code.replace("$p.Kill($true)", "throw 'kill-was-denied'") + recorders
                      + "function Stop-Promotion($c,$w){throw $w}\n"
                      "$r=Invoke-Bounded -Step 'version-check' -Exe 'pwsh.exe' -ArgList @('-NoProfile','-Command','Start-Sleep -Seconds 4') -Cwd $PSScriptRoot -TimeoutSec 1\n"
                      "'STEPS ' + (ConvertTo-Json -InputObject @($evidence.steps) -Depth 4 -Compress)\n", encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver)], text=True, capture_output=True, timeout=120)
    assert r.returncode == 0, (r.stdout, r.stderr)
    steps = json.loads(next(l for l in r.stdout.splitlines() if l.startswith("STEPS "))[6:])
    assert [s["name"] for s in steps] == ["version-check-kill"] and steps[0]["killError"] == "kill-was-denied" and "kill-was-denied" in steps[0]["outcome"], steps


def test_codex_pin_names_its_evidence_without_a_path_of_this_machine(tmp_path):
    # r30: without a folder too. The repository is public, and a run folder names nothing there; promotedAt says which promotion it was.
    pin = json.loads((ROOT / "tools" / "coordination" / "codex-pin.json").read_text(encoding="utf-8"))
    assert pin["promotionEvidence"] == "promotion.json"
    code, log, ev, step, written, _ = _promote(tmp_path, "deny")
    assert code == 0, log
    assert json.loads(written.read_text(encoding="utf-8"))["promotionEvidence"] == "promotion.json"
    doc = (ROOT / "docs" / "lane-containment.md").read_text(encoding="utf-8")
    egress = doc[doc.index("### Network egress under"):doc.index("## Lane worktree retirement")]
    assert not re.search(r"fleet-runs|PC-|\blane-[A-Z0-9]", egress), "a host name or a private run folder"


def test_codex_pin_tracked_pin_keeps_the_entry_it_replaced():
    pin = json.loads((ROOT / "tools" / "coordination" / "codex-pin.json").read_text(encoding="utf-8"))
    previous = pin["previous"]
    assert previous == {"version": "0.160.1", "windowsSandbox": "elevated",
                        "probedModels": ["gpt-6.1-sol", "gpt-6-luna", "gpt-6-astra"]}
    assert previous["version"] != pin["version"]


@pytest.mark.parametrize("case", ["version-moved", "same-version-again", "no-old-pin", "unreadable-old-pin"])
def test_codex_pin_promoter_keeps_the_replaced_pin_as_previous(tmp_path, case):
    older = {"version": "7.7.7", "windowsSandbox": "unelevated", "probedModels": ["gpt-6-sol"]}
    old = {"schema": "mlv-app/codex-pin/v1", "version": "8.8.8", "windowsSandbox": "elevated",
           "probedModels": ["gpt-6-luna", "gpt-6-astra"], "modelsFetchedAt": "2026-10-12T19:40:32Z", "previous": older}
    if case == "same-version-again":
        old["version"] = PIN_VERSION
    if case != "no-old-pin":
        (tmp_path / "codex-pin.json").write_text("{broken" if case == "unreadable-old-pin" else json.dumps(old), encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny")
    assert code == 0, log
    written = json.loads(pin.read_text(encoding="utf-8"))
    want = {"version-moved": {k: old[k] for k in ("version", "windowsSandbox", "probedModels")},
            "same-version-again": older}.get(case)
    assert written.get("previous") == want, written


def test_codex_pin_promoter_refuses_when_the_old_pin_cannot_be_read(tmp_path):
    # r24 (A3): a reader that held the pin for a moment made the promoter drop `previous` and still say PROMOTED. The
    # copy opens the pin exclusively just before the read and lets go again before the write.
    old = json.dumps({"version": "8.8.8", "windowsSandbox": "elevated", "probedModels": ["gpt-6-luna"]})
    (tmp_path / "codex-pin.json").write_text(old, encoding="utf-8")
    text = PROMOTER.read_text(encoding="utf-8")
    before, after = "# The pin being replaced stays as `previous`", "try {\n    $tmp = "
    assert text.count(before) == 1 and text.count(after) == 1
    text = text.replace(before, "$held = [IO.File]::Open($PinFile, 'Open', 'Read', 'None')\n" + before).replace(after, "$held.Dispose()\n" + after)
    copy = tmp_path / "Promote-CodexPin.ps1"; copy.write_text(text, encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy)
    assert code == 16 and "could not be read" in ev["result"], log
    assert pin.read_text(encoding="utf-8") == old, "the old pin stays as it was"


@pytest.mark.parametrize("case", ["access-denied", "a-folder"])
def test_codex_pin_promoter_refuses_an_old_pin_that_it_cannot_look_at(tmp_path, case):
    # r33 (sol 6): File.Exists answers false for "access denied" too, so an old pin that nobody could look at was replaced as if there were none.
    # The copy takes the right to look away just before the read, and writes down that File.Exists now says false.
    pin_file = tmp_path / "codex-pin.json"; old = json.dumps({"version": "8.8.8", "windowsSandbox": "elevated", "probedModels": ["gpt-6-luna"]})
    before = "# The pin being replaced stays as `previous`"; text = PROMOTER.read_text(encoding="utf-8"); assert text.count(before) == 1
    if case == "a-folder": pin_file.mkdir(); deny = ""
    else:
        pin_file.write_text(old, encoding="utf-8")
        deny = "".join("[void](icacls.exe %s /deny '*S-1-1-0:(%s)'); if($LASTEXITCODE){throw 'icacls failed'}\n" % a for a in (("$PinFile", "RA,RD"), ("(Split-Path -Parent $PinFile)", "RD")))
    copy = tmp_path / "Promote-CodexPin.ps1"
    copy.write_text(text.replace(before, deny + "[IO.File]::WriteAllText((Join-Path $EvidenceDir 'exists.txt'), [string][IO.File]::Exists($PinFile))\n" + before), encoding="utf-8")
    try: code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy)
    finally:
        if deny:
            for path in (tmp_path, pin_file): subprocess.run(["icacls.exe", str(path), "/remove:d", "*S-1-1-0"], capture_output=True, check=False)
    assert (tmp_path / "evidence" / "exists.txt").read_text(encoding="utf-8") == "False"
    assert code == 16 and "could not be read, nothing was written" in ev["result"], log
    assert not list(pin_file.iterdir()) if case == "a-folder" else pin_file.read_text(encoding="utf-8") == old, "the old pin stays as it was"
    assert not list(tmp_path.glob("codex-pin.json.tmp*"))


def test_codex_pin_promoter_refuses_when_another_promotion_published_in_between(tmp_path):
    # r24 (A3): the pin that is read must be the pin that is replaced, or `previous` names the wrong one.
    (tmp_path / "codex-pin.json").write_text(json.dumps({"version": "7.7.7", "windowsSandbox": "elevated", "probedModels": ["gpt-6-sol"]}),
                                             encoding="utf-8")
    other = json.dumps({"version": "8.8.8", "windowsSandbox": "elevated", "probedModels": ["gpt-6-luna"]})
    (tmp_path / "other.json").write_text(other, encoding="utf-8")
    text = PROMOTER.read_text(encoding="utf-8")
    anchor = "try {\n    $tmp = "
    assert text.count(anchor) == 1
    copy = tmp_path / "Promote-CodexPin.ps1"
    copy.write_text(text.replace(anchor, "[IO.File]::Copy((Join-Path $PSScriptRoot 'other.json'), $PinFile, $true)\n" + anchor), encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy)
    assert code == 16 and "changed during this promotion" in ev["result"], log
    assert pin.read_text(encoding="utf-8") == other, "the other promotion's pin stays"
    assert not list(tmp_path.glob("codex-pin.json.tmp*"))


@pytest.mark.parametrize("same_version", [False, True])
def test_codex_pin_promoter_keeps_a_replaced_pin_that_lists_no_models(tmp_path, same_version):
    # r36 (adversary A2): a pin without probedModels was replaced and left no `previous`; a lane reads such a pin as "none probed".
    legacy = {"version": "7.7.7", "windowsSandbox": "elevated"}
    old = {"version": PIN_VERSION, "windowsSandbox": "elevated", "probedModels": ["gpt-6-luna"], "previous": legacy} if same_version else legacy
    (tmp_path / "codex-pin.json").write_text(json.dumps(old), encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny")
    assert code == 0, log
    assert json.loads(pin.read_text(encoding="utf-8"))["previous"] == {"version": "7.7.7", "windowsSandbox": "elevated", "probedModels": []}, log


@pytest.mark.parametrize("error_text,exit_code,taken", [("", 0, True), (" \r\n" * 3000, 0, True), ("", 7, False), ("warning", 0, False), ("\x0b", 0, False)])
def test_codex_pin_promoter_refuses_a_resolver_run_that_a_lane_refuses(tmp_path, error_text, exit_code, taken):
    # r36 (adversary A6): a good answer from a resolver that ended with exit code 7 was probed and could be published.
    copy_dir = tmp_path / "promoter"; copy_dir.mkdir()
    (copy_dir / "Promote-CodexPin.ps1").write_bytes(PROMOTER.read_bytes())
    answer = '{"ok": true, "tier": "sol", "resolvedModel": "gpt-6.2-sol"}'
    (copy_dir / "resolve-codex-tier.py").write_text("import sys\nsys.stdout.write(%r); sys.stderr.write(%r); sys.exit(%d)\n" % (answer, error_text, exit_code), encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, promoter=copy_dir / "Promote-CodexPin.ps1", extra_args=["-Tiers", "sol"])
    assert step["model-sol"]["outcome"].startswith("OK" if taken else "FAILED"), log
    assert pin.exists() is taken and (code == 0) is taken and (taken or code == 18), log


def test_codex_pin_promoter_refuses_a_resolver_whose_error_text_cannot_be_read(tmp_path):
    # r36 (second adversary pass, A2): a read of stderr that failed reached the gate as '', the same as a blank stream.
    text = PROMOTER.read_text(encoding="utf-8"); read = "$e = $p.StandardError.ReadToEndAsync()"; assert text.count(read) == 1
    lost = ("$e = if ($Step -like 'model-*') { [System.Threading.Tasks.Task]::FromException[string]([System.IO.IOException]::new('error-text-was-lost')) } "
            "else { $p.StandardError.ReadToEndAsync() }")
    copy_dir = tmp_path / "promoter"; copy_dir.mkdir()
    (copy_dir / "Promote-CodexPin.ps1").write_text(text.replace(read, lost), encoding="utf-8")
    (copy_dir / "resolve-codex-tier.py").write_text("print(%r)\n" % '{"ok": true, "tier": "sol", "resolvedModel": "gpt-6.2-sol"}', encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None, promoter=copy_dir / "Promote-CodexPin.ps1", extra_args=["-Tiers", "sol"])
    assert code == 18 and "could not be read" in ev["result"] and not pin.exists(), log


@pytest.mark.parametrize("unseen", ["\u00ad", "\u200b", "\x00"])
def test_codex_pin_promoter_compares_the_pin_it_replaces_character_by_character(tmp_path, unseen):
    # r36 (second adversary pass, A8): -cne takes a soft hyphen for nothing, so a pin saved in between was replaced all the same.
    first = json.dumps({"version": "7.7.7", "windowsSandbox": "elevated", "probedModels": ["gpt-6-sol"]})
    second = first.replace("7.7.7", "7.7.7" + unseen)
    (tmp_path / "codex-pin.json").write_text(first, encoding="utf-8"); (tmp_path / "other.json").write_text(second, encoding="utf-8")
    text = PROMOTER.read_text(encoding="utf-8"); anchor = "try {\n    $tmp = "; assert text.count(anchor) == 1
    copy = tmp_path / "Promote-CodexPin.ps1"
    copy.write_text(text.replace(anchor, "[IO.File]::Copy((Join-Path $PSScriptRoot 'other.json'), $PinFile, $true)\n" + anchor), encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy)
    assert code == 16 and "changed during this promotion" in ev["result"], log
    assert pin.read_text(encoding="utf-8") == second, "the other save stays"


def test_codex_pin_promoter_checks_and_moves_under_one_lock(tmp_path):
    # r36 (adversary A1): two promoters could both pass the last check, and the second one's `previous` then named a pin it did not replace.
    # The copy asks, just before the check and just before the move, whether a second promoter could take the lock.
    text = PROMOTER.read_text(encoding="utf-8")
    probe = ("try { [IO.File]::Open(\"$PinFile.lock\", 'OpenOrCreate', 'ReadWrite', 'None').Dispose(); $state = 'free' } catch { $state = 'held' }\n"
             "    [IO.File]::AppendAllText((Join-Path $EvidenceDir 'lock.txt'), \"$state \")\n    ")
    for anchor in ("if (-not [string]::Equals((Read-PinText), $replacedText,", "Move-Item -LiteralPath $tmp"):
        assert text.count(anchor) == 1
        text = text.replace(anchor, probe + anchor)
    copy = tmp_path / "Promote-CodexPin.ps1"; copy.write_text(text, encoding="utf-8")
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", promoter=copy)
    assert code == 0, log
    assert (tmp_path / "evidence" / "lock.txt").read_text(encoding="utf-8").split() == ["held", "held"], log
    assert not Path(str(pin) + ".lock").exists()


def test_codex_pin_promoter_publishes_nothing_while_another_one_holds_the_lock(tmp_path):
    old = json.dumps({"version": "7.7.7", "windowsSandbox": "elevated", "probedModels": ["gpt-6-sol"]})
    (tmp_path / "codex-pin.json").write_text(old, encoding="utf-8")
    with open(tmp_path / "codex-pin.json.lock", "w", encoding="utf-8"):
        code, log, ev, step, pin, _ = _promote(tmp_path, "deny")
    assert code == 16 and "pin write failed" in ev["result"], log
    assert pin.read_text(encoding="utf-8") == old and not list(tmp_path.glob("codex-pin.json.tmp*"))


def test_codex_pin_claims_only_the_tiers_that_were_probed():
    # r24 (A8): terra is a codex lane too, and no promotion has probed it. The promoter must say so while that is true.
    launcher = CANDIDATE.read_text(encoding="utf-8")
    promoter = PROMOTER.read_text(encoding="utf-8")
    lanes = set(re.findall(r"engine = 'codex';\s+tier = '([a-z]+)'", launcher))
    default = re.search(r"\[string\[\]\]\$Tiers = @\(([^)]*)\)", promoter).group(1)
    probed_by_default = set(re.findall(r"'([a-z]+)'", default))
    pin = json.loads((ROOT / "tools" / "coordination" / "codex-pin.json").read_text(encoding="utf-8"))
    recorded = {tier for tiers in pin["probedTiers"].values() for tier in tiers}
    assert recorded == probed_by_default == {"sol", "luna", "astra"} and lanes - recorded == {"terra"}
    assert "EVERY lane tier" not in promoter
    assert "default sol, luna, astra; not terra" in promoter


def _workstation_pin_install_lines(setup):
    return [l for l in setup.splitlines()
            if re.match(r"""\s*\[void\]\(Invoke-Native -Exe 'npm' -Arguments @\('install', '--prefix', \$pinDir, "@openai/codex@\$CodexPinVersion"\)\)\s*$""", l)]


def _egress_verdicts(doc):
    table = doc[doc.index("| Probe | Unsandboxed control |"):].split("\n\n", 1)[0].splitlines()
    return [(row.split("|")[1].strip(),) + tuple(cell.strip().split()[0].rstrip(",;:") for cell in row.split("|")[2:6])
            for row in table[2:]]


# probe, control, elevated, unelevated, measured on the pinned version.
EGRESS_VERDICTS = [("DNS resolve", "OK", "OK", "OK", "yes"), ("TCP 443 connect", "OK", "BLOCKED", "OK", "yes"),
                   ("HTTPS GET, default client", "200", "BLOCKED", "fails", "yes"),
                   ('HTTPS GET, proxy bypassed (`curl --noproxy "*"`)', "200", "BLOCKED", "fails", "yes"),
                   ("HTTP GET :80, proxy bypassed", "200", "BLOCKED", "200", "yes")]


def test_codex_pin_guards_see_the_installer_call_and_every_measured_cell():
    version = json.loads((ROOT / "tools" / "coordination" / "codex-pin.json").read_text(encoding="utf-8"))["version"]
    setup = (ROOT / "tools" / "workstation" / "Setup-MlvWorkstation.ps1").read_text(encoding="utf-8")
    doc = (ROOT / "docs" / "lane-containment.md").read_text(encoding="utf-8")
    assert len(_workstation_pin_install_lines(setup)) == 1
    assert _egress_verdicts(doc) == EGRESS_VERDICTS
    assert f"(`elevated` for {version})" in doc
    # Each guard refuses the edit it exists for.
    call = _workstation_pin_install_lines(setup)[0]
    assert not _workstation_pin_install_lines(setup.replace(call, "# " + call.strip()))
    for old, new in (("| BLOCKED (curl exit 7) | 200 |", "| 200 | 200 |"), ("(A records returned) | yes |", "(A records returned) | no |"),
                     ("| HTTP GET :80, proxy bypassed |", "| HTTPS GET :443, proxy bypassed |")):
        assert doc.count(old) == 1, old
        assert _egress_verdicts(doc.replace(old, new)) != EGRESS_VERDICTS, new


SETUP_SCRIPT = ROOT / "tools" / "workstation" / "Setup-MlvWorkstation.ps1"
# r24 (A2): what the installed file does when asked for its version.
CODEX_CMD_ANSWERS = {"installed": "@echo codex-cli 2.0.0\r\n", "older-version-in-the-folder": "@echo codex-cli 1.0.0\r\n",
                     "no-answer": "@echo off\r\n", "fails": "@echo codex-cli 2.0.0\r\n@exit /b 3\r\n",
                     # r33 (sol 1)
                     "two-versions": "@echo codex-cli 2.0.0\r\n@echo codex-cli 1.0.0\r\n", "not-a-version": "@echo codex-cli unknown\r\n",
                     # r35 (sol 1): with the older version on stdout, Packages ran npm over the file.
                     "two-streams": "@echo codex-cli 2.0.0\r\n@echo codex-cli 1.0.0 1>&2\r\n", "two-streams-older-first": "@echo codex-cli 1.0.0\r\n@echo codex-cli 2.0.0 1>&2\r\n",
                     "installed-with-a-warning": "@echo codex-cli 2.0.0\r\n@echo npm warn config 1>&2\r\n"}
# r26 (sol 3): a pin that lanes run: a codex.cmd they can start, and a list that holds the model of the lane.
LANE_MODEL = "gpt-6.2-sol"
GOOD_PIN = {"version": "2.0.0", "windowsSandbox": "elevated", "probedModels": [LANE_MODEL]}
# r28: the whole good line of Verify.
VERIFY_GOOD_LINE = r"tracked codex lane pin 2\.0\.0 : codex\.cmd reported 2\.0\.0 in [0-9]+(\.[0-9]+)? s; the launcher decides again for each lane  \[[^\]]+codex\.cmd\]"


def _launchable_codex(folder):
    # The text of a codex.cmd that says 2.0.0 and that the launcher starts.
    child = folder / "says-2.0.0.ps1"; child.write_text("[Console]::Out.Write(\"codex-cli 2.0.0`n\"); exit 0\n", encoding="ascii")
    return f'@echo off\r\n"{PWSH}" -NoProfile -NonInteractive -File "{child}" %*\r\n'


def _setup_pin_code():
    lines = SETUP_SCRIPT.read_text(encoding="utf-8").splitlines()
    names = ("Invoke-GitTraceScrubbed", "Get-CodexCmdVersion", "Get-CodexShimRefusal", "ConvertFrom-CodexTierResult", "Get-CodexLanePinReport")
    return ("".join(_ps_function(SETUP_SCRIPT, n) for n in names if "function %s {" % n in lines)
            + "".join(l + "\n" for l in lines if l.startswith("$CodexNpmShimPattern = ")))


def _report_call(pin, root, models=None):
    # -> $r. A Verify that takes no models is asked as well, so that it fails on its answer.
    known = ";".join("%s=[pscustomobject]@{Version='%s';Unverified=''}" % m for m in (models or {"sol": LANE_MODEL}).items())
    return ("$m=if((Get-Command Get-CodexLanePinReport).Parameters.ContainsKey('Models')){@{Models=[ordered]@{%s}}}else{@{}}\n"
            "$r=Get-CodexLanePinReport -PinFile %s -LanePinRoot %s @m\n" % (known, pin, root))


@pytest.mark.parametrize("case", ["installed", "older-version-in-the-folder", "no-answer", "fails", "only-previous-installed", "unreadable-pin"])
def test_workstation_verify_reports_the_tracked_lane_pin(tmp_path, case):
    root = tmp_path / "lane-pins"
    exe = root / ("2.0.0" if case in CODEX_CMD_ANSWERS else "1.0.0") / "node_modules" / ".bin" / "codex.cmd"
    text = _launchable_codex(tmp_path) if case == "installed" else CODEX_CMD_ANSWERS.get(case, "@echo codex-cli 1.0.0\r\n")
    exe.parent.mkdir(parents=True); exe.write_text(text, encoding="ascii")
    pin = tmp_path / "codex-pin.json"
    pin.write_text("{broken" if case == "unreadable-pin" else json.dumps(GOOD_PIN), encoding="utf-8")
    driver = tmp_path / "driver.ps1"
    driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n" + _setup_pin_code()
                      + _report_call("$args[0]", "$args[1]") + "$r | ConvertTo-Json -Compress\n", encoding="ascii")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(pin), str(root)],
                       text=True, capture_output=True, timeout=60)
    assert r.returncode == 0, (r.stdout, r.stderr)
    report = json.loads(r.stdout)
    assert report["Installed"] is (case == "installed"), report
    assert ("unreadable" if case == "unreadable-pin" else "2.0.0") in report["Line"], report
    setup = SETUP_SCRIPT.read_text(encoding="utf-8")
    assert "Get-CodexLanePinReport -PinFile (Join-Path $Repo 'tools\\coordination\\codex-pin.json')" in setup


def _pin_table():
    # Pins as text. The folder holds a codex 2.0.0 that says so.
    good = dict(GOOD_PIN); probed = {"probedModels": [LANE_MODEL]}
    sandboxes = ["elevated", "unelevated", "Elevated", "ELEVATED", "UnElevated", " elevated", "elevated\n", "danger-full-access", "", None, 1, True, ["elevated"], ["elevated", "unelevated"]]
    versions = ["2.0.0", " 2.0.0", "2.0.0 ", "2.0.0\n", "v2.0.0", "2.0", "2.0.0.0", "2.0.0-", "2.0.1", "..\\2.0.0", "", None, 2, ["2.0.0"]]
    table = [json.dumps({"version": v, "windowsSandbox": s, **probed}) for v in versions for s in sandboxes]
    tail = ',"probedModels":["%s"]}' % LANE_MODEL
    table += [json.dumps({"version": "2.0.0", **probed}), json.dumps({"windowsSandbox": "elevated", **probed}), json.dumps([good]), json.dumps([good, good]), json.dumps([good, {}]),
              '{"VERSION":"2.0.0","WindowsSandbox":"elevated"' + tail, '{"version":"2.0.0","windowsSandbox":"Elevated","WindowsSandbox":"elevated"' + tail,
              '{"version":"2.0.0","windowsSandbox":"Elevated","windowsSandbox":"elevated"' + tail, "{}", "[]", "null", '"2.0.0"', "{broken", ""]
    # r26: what the pin says it probed.
    table += [json.dumps(dict(good, probedModels=m)) for m in ([], None, "", LANE_MODEL, [[LANE_MODEL]], [LANE_MODEL.upper()], [LANE_MODEL + "-mini"], ["gpt-6-luna"],
                                                               ["gpt-6-luna", LANE_MODEL], [None, 1, LANE_MODEL], {"a": LANE_MODEL}, 6.2, True)]
    return table + [json.dumps({"version": "2.0.0", "windowsSandbox": "elevated"})]


def _lane_and_verify(tmp_path, cases):
    # [[pin file, pin root, PATH or "", PATHEXT or ""]] -> [[pin state, does a sol lane run on the pin, Verify's Installed, Verify's line]].
    # Both sides are the real functions on real files; the launcher's version probe really starts what it finds.
    launcher = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"; text = launcher.read_text(encoding="utf-8")
    constants = [l for l in text.splitlines() if re.match(r"\$CODEX_(PIN_(EXE_RELATIVE|VERSION_PATTERN|WINDOWS_SANDBOXES|IN_FORCE_STATES)|VERSION_PROBE) = ", l)]
    assert len(constants) == 5
    names = ("Get-CodexCliVersion", "Use-PreviousCodexPin", "Test-CodexPinPath", "Resolve-CodexExe", "Get-CodexVersionProbeNote", "Test-PinModelUnprobed")
    (tmp_path / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
    driver = tmp_path / "driver.ps1"
    driver.write_text("$TimeoutSec=120\n" + text[text.index("# BEGIN Assert-CodexCommandLineFits"):text.index("# END Assert-CodexCommandLineFits")]
                      + "\n" + "".join(_ps_function(launcher, n) for n in names) + _setup_pin_code()
                      + "$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest; $path=$env:PATH; $ext=$env:PATHEXT\n"
                      "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n" + "\n".join(constants) + "\n"
                      "  $env:PATH=if($c[2]){$c[2]}else{$path}; $env:PATHEXT=if($c[3]){$c[3]}else{$ext}\n"
                      "  $lane=Resolve-CodexExe -ConfiguredExe 'g' -RealExe 'g' -ReadLane $true -PinFile $c[0] -PinRoot $c[1] -Clock ([Diagnostics.Stopwatch]::new()) -BudgetMs 60000\n"
                      "  $runs=$CODEX_PIN_IN_FORCE_STATES -ccontains $lane.pinState -and -not (Test-PinModelUnprobed -ExeStamp $lane -Model '" + LANE_MODEL + "')\n  "
                      + _report_call("$c[0]", "$c[1]").replace("\n", "\n  ")
                      + ",@($lane.pinState,$runs,$r.Installed,$r.Line,$lane.detail) }\n"
                      "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 3))\n", encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path / "cases.json"), str(tmp_path / "out.json")],
                       text=True, capture_output=True, timeout=500)
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads((tmp_path / "out.json").read_text(encoding="utf-8-sig"))
    assert len(got) == len(cases)
    return got


def test_workstation_verify_and_the_launcher_agree_on_every_pin(tmp_path):
    # r25 (sol 3): Verify said OK for windowsSandbox "Elevated", which the launcher refuses. Both real functions read the same files.
    # r26: the launcher's real version probe runs too, and a pin that did not probe the lane's model is not in use for that lane.
    exe = tmp_path / "root" / "2.0.0" / "node_modules" / ".bin" / "codex.cmd"
    exe.parent.mkdir(parents=True); exe.write_text(_launchable_codex(tmp_path), encoding="ascii")
    table = _pin_table()
    for i, text in enumerate(table): (tmp_path / ("pin-%d.json" % i)).write_text(text, encoding="utf-8")
    got = _lane_and_verify(tmp_path, [[str(tmp_path / ("pin-%d.json" % i)), str(tmp_path / "root"), "", ""] for i in range(len(table))])
    wrong = [(text, row) for text, row in zip(table, got) if row[2] is not row[1]]
    assert not wrong, wrong[:5]
    assert {row[0] for row in got} == {"PINNED", "PIN_INVALID", "PIN_EXE_MISSING"}
    line = got[table.index(json.dumps(dict(GOOD_PIN, windowsSandbox="Elevated")))][3]
    assert "INVALID" in line and "windowsSandbox is 'Elevated'" in line, line
    state, runs, installed, line = got[table.index(json.dumps(dict(GOOD_PIN, probedModels=[])))][:4]
    assert state == "PINNED" and not runs and "not of [sol (%s)]" % LANE_MODEL in line, line


def test_workstation_verify_and_the_launcher_agree_on_every_codex_cmd(tmp_path):
    # r26 (sol 3): "@echo codex-cli 0.168.0" was OK in Verify, but the launcher starts only a native program that gets the arguments.
    good = _launchable_codex(tmp_path); line = good.split("\r\n")[1]; child = line.split('"')[3]
    js = tmp_path / "says-2.0.0.js"; js.write_text("console.log('codex-cli 2.0.0')\n", encoding="ascii")
    npm = _NPM_SHIM.replace("node_modules\\@openai\\codex\\bin\\codex.js", "codex.js"); assert npm != _NPM_SHIM
    two = tmp_path / "says-two.ps1"; two.write_text("[Console]::Out.Write(\"codex-cli 2.0.0`ncodex-cli 1.0.0`n\"); exit 0\n", encoding="ascii")  # r33 (sol 1)
    batch = tmp_path / "batch-node"; batch.mkdir(); (batch / "node.cmd").write_text("@echo codex-cli 2.0.0\r\n", encoding="ascii")
    path = os.environ["PATH"]
    rows = {"good": good, "no-echo-line": line, "upper-case": good.replace("@echo off", "@ECHO OFF"), "blank-lines": "\r\n" + good + "\r\n\r\n", "line-feeds": good.replace("\r\n", "\n"),
            "bare-program": good.replace(f'"{PWSH}"', PWSH), "full-path": good.replace(PWSH, shutil.which(PWSH)), "npm": npm, "npm-line-feeds": npm.replace("\r\n", "\n"),
            "node-line": f'@echo off\r\nnode.exe "{js}" %*\r\n',
            "sol": "@echo codex-cli 2.0.0\r\n", "no-arguments": good.replace(" %*", ""), "quoted-arguments": good.replace("%*", '"%*"'), "arguments-twice": good.replace("%*", "%* %*"),
            "first-argument": good.replace("%*", "%1"), "second-command": good.replace("%*", "%* & rem"), "second-line": good + "@rem\r\n", "setlocal": "@setlocal\r\n" + good,
            "batch-program": f'@echo off\r\ncmd.exe /d /c "{batch / "node.cmd"}" %*\r\n', "command-text": f"@echo off\r\n{PWSH} -NoProfile -Command \"& '{child}'\" %*\r\n",
            "argument-after-the-script": good.replace(" %*", " -Extra %*"), "variable": good.replace("-NoProfile", "%NOTHING% -NoProfile"), "caret": good.replace("-NoProfile", "^-NoProfile"),
            "at-sign": "@" + line, "not-ascii": "@rem \u00e9\r\n" + good, "npm-no-script": _NPM_SHIM, "npm-extra-line": npm + "@rem\r\n",
            "two-versions": good.replace(child, str(two))}
    for name, said in (("two-streams", "codex-cli 1.0.0"), ("same-version-on-both-streams", "codex-cli 2.0.0"), ("warning-on-the-error-stream", "npm warn config")):  # r35 (sol 1)
        script = tmp_path / (name + ".ps1"); script.write_text("[Console]::Out.Write(\"codex-cli 2.0.0`n\"); [Console]::Error.Write(\"%s`n\"); exit 0\n" % said, encoding="ascii")
        rows[name] = good.replace(child, str(script))
    cases = []
    (tmp_path / "pin.json").write_text(json.dumps(GOOD_PIN), encoding="utf-8")
    todo = [(name, text, "", "") for name, text in rows.items()] + [("npm-batch-node-first", npm, f"{batch};{path}", ""), ("npm-relative-entry", npm, f"rel;;{path}", ""),
                                                                   ("npm-odd-pathext", npm, "", ".EXE;\\..\\cmd.exe"), ("npm-no-node", npm, str(tmp_path), "")]
    for i, (name, text, use_path, ext) in enumerate(todo):
        exe = tmp_path / ("root-%d" % i) / "2.0.0" / "node_modules" / ".bin" / "codex.cmd"
        exe.parent.mkdir(parents=True); exe.write_bytes(text.encode("cp1252")); (exe.parent / "codex.js").write_bytes(js.read_bytes())
        cases.append([str(tmp_path / "pin.json"), str(tmp_path / ("root-%d" % i)), use_path, ext])
    # sol's literal input.
    exe = tmp_path / "root-sol" / "0.168.0" / "node_modules" / ".bin" / "codex.cmd"; exe.parent.mkdir(parents=True); exe.write_bytes(b"@echo codex-cli 0.168.0")
    (tmp_path / "pin-sol.json").write_text(json.dumps(dict(GOOD_PIN, version="0.168.0")), encoding="utf-8")
    todo.append(("sol-literal",)); cases.append([str(tmp_path / "pin-sol.json"), str(tmp_path / "root-sol"), "", ""])
    got = {name: row for (name, *_), row in zip(todo, _lane_and_verify(tmp_path, cases))}
    assert not got["sol-literal"][1] and got["sol-literal"][0] == "PIN_VERSION_MISMATCH", got["sol-literal"]
    wrong = {name: row for name, row in got.items() if row[2] is not row[1]}
    assert not wrong, wrong
    state, _, _, line, detail = got["two-versions"]
    assert state == "PIN_VERSION_MISMATCH" and "ended with exit code 0 and no single version: codex-cli 2.0.0 codex-cli 1.0.0" in detail, got["two-versions"]
    assert "NOT VERIFIED" in line and "gave no usable answer (exit code 0) codex-cli 2.0.0 codex-cli 1.0.0" in line, line
    state, _, _, line, detail = got["two-streams"]; ambiguous = "gave an ambiguous answer (exit code 0): 2.0.0 in its output and 1.0.0 in its error text"
    assert state == "PIN_VERSION_MISMATCH" and ambiguous in detail and "NOT VERIFIED" in line and ambiguous in line, got["two-streams"]
    in_use = {name for name, row in got.items() if row[1]}
    assert {"good", "no-echo-line", "upper-case", "blank-lines", "line-feeds", "bare-program", "full-path", "same-version-on-both-streams", "warning-on-the-error-stream"} <= in_use, got
    assert not shutil.which("node") or {"npm", "npm-line-feeds", "node-line", "npm-relative-entry"} <= in_use, got
    assert "sol" not in in_use and "is neither npm's shim nor one line" in got["sol"][3] and "does not end in exactly one unquoted '%*'" in got["sol"][4], got["sol"]


def test_workstation_shim_rule_is_never_looser_than_the_launchers(tmp_path):
    # Generated codex.cmd texts through both real rules; nothing is started. Verify may refuse one that the launcher takes, never the reverse.
    native = tmp_path / "native"; native.mkdir(); batch = tmp_path / "batch"; batch.mkdir(); (batch / "node.cmd").write_text("", encoding="ascii")
    for name in ("codex.exe", "node.exe", "pwsh.exe", "powershell.exe", "cmd.exe", "codex.com", "x.js"): (native / name).write_bytes(b"MZ")
    rng = random.Random(26); full = str(native) + "\\"
    heads = ["@echo off\r\n"] * 4 + ["", "", "@ECHO  OFF \r\n", "\r\n", "@setlocal\r\n", "@echo on\r\n", "@echo off & rem\r\n", "@echo off\r\n@echo off\r\n", "echo off\r\n"]
    programs = [q % (p + n) for q in ('"%s"', "%s") for p in (full, full, "", full.replace("\\", "/"), "native\\", "C:", "\\", "@", "%~dp0") for n in ("codex.exe", "node.exe", "pwsh.exe", "PowerShell.EXE")]
    programs += ["cmd.exe", "codex.com", "codex", "codex.cmd", full + "absent\\codex.exe", '"%scodex.exe"x' % full, '""', "echo", ""]
    words = ["-File", "-File", "-NoProfile", "-NonInteractive", "-nologo", "x.js", "x.js", '"x y.js"', '"-File"', "-Command", "-e", '""', '"a\\"', "a\\", "a,b", '"a,b"', "a=b", "%1", '"%PATH%"', "!x!", 'a"b"', "a^b", '"a&b"', "(", "\u00e9", "\t"]
    ends = [" %*\r\n"] * 8 + [" %*", " %* \r\n\r\n", "\t%*\n", " %*\r", " %*\r\n@echo off\r\n", "%*\r\n", ' "%*"\r\n', " %* %*\r\n", "\r\n", " %* x\r\n", " %* | more\r\n", " %*\r\n@rem\r\n"]
    usual = [("codex.exe", []), ("codex.exe", ["-x", '"a b"']), ("node.exe", ["x.js"]), ("pwsh.exe", ["-NoProfile", "-File", "x.js"]), ("powershell.exe", ["-File", '"x y.js"'])]
    texts = []
    for i in range(3000):
        # None to three parts leave a text that both take, so that a single wrong part decides most rows.
        program, args = rng.choice(usual); args = list(args); head, end, program = "@echo off\r\n", " %*\r\n", rng.choice(['"%s"', "%s"]) % (rng.choice([full, ""]) + program)
        for part in rng.sample(["head", "program", "word", "word", "end"], rng.choice([0, 1, 1, 2, 3])):
            if part == "head": head = rng.choice(heads)
            elif part == "program": program = rng.choice(programs)
            elif part == "end": end = rng.choice(ends)
            elif args and rng.random() < 0.3: args.pop(rng.randrange(len(args)))
            else: args.insert(rng.randint(0, len(args)), rng.choice(words))
        texts.append(head + program + "".join(rng.choice([" ", " ", "  "]) + a for a in args) + end)
    script = "node_modules\\@openai\\codex\\bin\\codex.js"
    for rel in ("codex.js", "..\\codex.js", "\\codex.js", "absent.js", "C:\\codex.js", "codex.js:x", "a%b.js"): texts += [_NPM_SHIM.replace(script, rel), _NPM_SHIM.replace(script, rel).replace("\r\n", "\n"), _NPM_SHIM.replace(script, rel) + " "]
    paths = [str(native), str(batch) + ";" + str(native), "native;" + str(native), '"%s"; ' % native, "native", str(native) + "\\."]
    cases = [[t, paths[i % len(paths)] if t.startswith("@ECHO off\r\nGOTO") or i % 5 == 0 else paths[0]] for i, t in enumerate(texts)]
    cases += [[_NPM_SHIM.replace(script, "codex.js"), p] for p in paths]
    (tmp_path / "bin").mkdir(); (tmp_path / "codex.js").write_text("", encoding="ascii"); (tmp_path / "bin" / "codex.js").write_text("", encoding="ascii")
    (tmp_path / "bin" / "codex.exe").write_bytes(b"MZ")
    (tmp_path / "cases.json").write_text(json.dumps(cases), encoding="utf-8")
    r = _cmdline_harness(tmp_path, _setup_pin_code() + f"""
$exe='{tmp_path / "bin" / "codex.cmd"}'; $env:PATHEXT='.COM;.EXE;.BAT;.CMD'; Set-Location -LiteralPath '{tmp_path}'
$cases=Get-Content -LiteralPath '{tmp_path / "cases.json"}' -Raw | ConvertFrom-Json
$out=foreach($c in $cases) {{
  [IO.File]::WriteAllText($exe, $c[0], [Text.Encoding]::Latin1); $env:PATH=$c[1]
  $lane=try {{ [void](Resolve-CodexShimLaunch -Exe $exe); '' }} catch {{ $_.Exception.Message }}
  ,@($lane, (Get-CodexShimRefusal -Exe $exe)) }}
[IO.File]::WriteAllText('{tmp_path / "out.json"}', (ConvertTo-Json -InputObject @($out) -Depth 3))
""")
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads((tmp_path / "out.json").read_text(encoding="utf-8-sig"))
    assert len(got) == len(cases)
    looser = [(c, lane) for c, (lane, verify) in zip(cases, got) if lane and not verify]
    assert not looser, looser[:5]
    both = sum(not lane and not verify for lane, verify in got); refused = sum(bool(lane) for lane, _ in got)
    stricter = [c for c, (lane, verify) in zip(cases, got) if verify and not lane]
    assert both > 700 and refused > 700 and len(stricter) < both / 4,(both, refused, len(stricter), stricter[:10])


def test_workstation_reads_the_npm_shim_with_the_launchers_pattern():
    literals = [re.findall(r"(?m)^\$%s = ('.*')$" % name, path.read_text(encoding="utf-8"))
                for name, path in (("NPM_CMD_SHIM_PATTERN", CANDIDATE), ("CodexNpmShimPattern", SETUP_SCRIPT))]
    assert len(literals[0]) == 1 and literals[0] == literals[1]


def test_workstation_verify_asks_for_the_model_of_every_codex_lane(tmp_path):
    launcher = CANDIDATE.read_text(encoding="utf-8"); setup = SETUP_SCRIPT.read_text(encoding="utf-8")
    tiers = set(re.findall(r"engine = 'codex';\s+tier = '([a-z]+)'", launcher))
    assert "-Models $laneModels" in setup and "$laneModels = Get-CodexLaneModels -Python $hookPy -Resolver (Join-Path $Repo 'tools\\coordination\\resolve-codex-tier.py')" in setup
    slugs = ("gpt-6.1-sol", "gpt-6.2-sol", "gpt-6-luna", "gpt-6.3-astra", "gpt-6.4-terra")
    cache = tmp_path / "models_cache.json"; write_codex_models_cache(cache, slugs)
    pin = tmp_path / "pin.json"; pin.write_text(json.dumps(dict(GOOD_PIN, probedModels=["gpt-6.2-sol", "gpt-6-luna", "gpt-6.3-astra"])), encoding="utf-8")
    exe = tmp_path / "2.0.0" / "node_modules" / ".bin" / "codex.cmd"; exe.parent.mkdir(parents=True); exe.write_text(_launchable_codex(tmp_path), encoding="ascii")
    driver = tmp_path / "driver.ps1"
    driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n" + _setup_pin_code() + _ps_function(SETUP_SCRIPT, "Get-CodexLaneModels")
                      + "$m=Get-CodexLaneModels -Python $args[0] -Resolver $args[1]; $r=Get-CodexLanePinReport -PinFile $args[2] -LanePinRoot $PSScriptRoot -Models $m\n"
                      "ConvertTo-Json -Compress -Depth 4 @{models=$m; report=$r}\n", encoding="utf-8")
    def ask():
        r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), sys.executable, str(ROOT / "tools" / "coordination" / "resolve-codex-tier.py"), str(pin)],
                           env=dict(os.environ, MLV_CODEX_MODELS_CACHE=str(cache)), text=True, capture_output=True, timeout=120)
        assert r.returncode == 0, (r.stdout, r.stderr)
        return json.loads(r.stdout)
    got = ask()
    assert set(got["models"]) == tiers and {k: v["Version"] for k, v in got["models"].items()} == {"sol": "gpt-6.2-sol", "luna": "gpt-6-luna", "terra": "gpt-6.4-terra", "astra": "gpt-6.3-astra"}
    line = got["report"]["Line"]
    assert got["report"]["Installed"] is False and "the pin lists the current model of [sol, luna, astra], not of [terra (gpt-6.4-terra)]" in line, line
    write_codex_models_cache(cache, slugs[:-1] + ("gpt-6-other",)); got = ask()["report"]
    assert got["Installed"] is False and "terra (current model not resolved)" in got["Line"], got
    pin.write_text(json.dumps(dict(GOOD_PIN, probedModels=list(slugs))), encoding="utf-8"); write_codex_models_cache(cache, slugs); got = ask()["report"]
    assert got["Installed"] is True and re.fullmatch(VERIFY_GOOD_LINE, got["Line"]), got


# r27 (sol 3): what the resolver could print for the tier TIER: stdout, stderr, exit code.
RESOLVER_GOOD = '{"ok": true, "tier": "TIER", "resolvedModel": "gpt-6.2-TIER", "fetchedAt": "2026-12-26T08:51:28Z", "clientVersion": "0.168.0"}'
RESOLVER_SAYS = {"normal": (RESOLVER_GOOD, "", 0), "no-spaces": (RESOLVER_GOOD.replace(" ", ""), "", 0), "line-feeds": ("\n" + RESOLVER_GOOD + "\n\n", "\n", 0),
                 "sol-literal": ('{"ok":false,"tier":"astra","resolvedModel": "gpt-6.2-TIER"}', "", 0), "ok-false": (RESOLVER_GOOD.replace("true", "false"), "", 0),
                 "another-tier": (RESOLVER_GOOD.replace('"tier": "TIER"', '"tier": "other"'), "", 0), "string-ok": (RESOLVER_GOOD.replace("true", '"true"'), "", 0),
                 "ok-1": (RESOLVER_GOOD.replace("true", "1"), "", 0), "no-ok": (RESOLVER_GOOD.replace('"ok": true, ', ""), "", 0), "no-tier": (RESOLVER_GOOD.replace('"tier": "TIER", ', ""), "", 0),
                 "slug-in-a-list": (RESOLVER_GOOD.replace('"gpt-6.2-TIER"', '["gpt-6.2-TIER"]'), "", 0), "slug-of-another-tier": (RESOLVER_GOOD.replace("gpt-6.2-TIER", "gpt-6.2-other"), "", 0),
                 "odd-slug": (RESOLVER_GOOD.replace("gpt-6.2-", "gpt-6..2-"), "", 0), "repeated-key": (RESOLVER_GOOD.replace('"ok": true', '"ok": false, "ok": true'), "", 0),
                 "odd-stamp": (RESOLVER_GOOD.replace("28Z", "28+00:60"), "", 0), "in-a-list": ("[" + RESOLVER_GOOD + "]", "", 0), "text-before": ("note\n" + RESOLVER_GOOD, "", 0),
                 "not-json": ('"resolvedModel": "gpt-6.2-TIER"', "", 0), "nothing": ("", "", 0), "exit-1": (RESOLVER_GOOD, "", 1), "error-text": (RESOLVER_GOOD, "warning", 0),
                 "vertical-tab": (RESOLVER_GOOD, "\x0b\n", 0),  # r35
                 # r36 (sol r35 1): 4097 spaces of error text lost the answer; only what JSON does not call white space may.
                 "blank-4096": (RESOLVER_GOOD, " " * 4096, 0), "blank-4097": (RESOLVER_GOOD, " " * 4097, 0), "blank-long": (RESOLVER_GOOD, " " * 70000, 0),
                 "blank-then-warning": (RESOLVER_GOOD, " " * 5000 + "warning", 0),
                 "typed-failure": ('{"ok": false, "tier": "TIER", "error": "no-tier-match:TIER"}', "", 1),
                 "ok-and-error": (OK_AND_ERROR.replace('"sol"', '"TIER"').replace("-sol", "-TIER"), "", 0)}


def _saying_resolver(folder, says):
    # A resolver that says what `says` holds for each tier.
    folder.mkdir(parents=True); script = folder / "resolve-codex-tier.py"
    (folder / "says.json").write_text(json.dumps({t: [x.replace("TIER", t) if isinstance(x, str) else x for x in RESOLVER_SAYS[name]] for t, name in says.items()}), encoding="utf-8")
    script.write_text("import json, pathlib, sys\nout, err, code = json.loads((pathlib.Path(__file__).parent / 'says.json').read_text())[sys.argv[sys.argv.index('--tier') + 1]]\n"
                      "sys.stdout.write(out); sys.stderr.write(err); sys.exit(code)\n", encoding="utf-8")
    return script


CODEX_TIERS = ("sol", "luna", "terra", "astra")


def test_workstation_verify_and_the_launcher_read_every_resolver_answer_alike(tmp_path):
    names = sorted(RESOLVER_SAYS); names += ["normal"] * (-len(names) % 4)
    rounds = [dict(zip(CODEX_TIERS, names[i:i + 4])) for i in range(0, len(names), 4)]
    paths = [str(_saying_resolver(tmp_path / ("resolver-%d" % i), says)) for i, says in enumerate(rounds)]
    (tmp_path / "paths.json").write_text(json.dumps(paths), encoding="utf-8")
    driver = tmp_path / "driver.ps1"
    driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest; $paths=Get-Content -LiteralPath $args[1] -Raw | ConvertFrom-Json\n"
                      + "".join(_ps_function(CANDIDATE, n) for n in ("ConvertFrom-CodexTierResult", "Resolve-CodexModelTier"))
                      + "$lane=foreach($RESOLVE_CODEX_TIER_SCRIPT in $paths){ $row=[ordered]@{}; foreach($t in 'sol','luna','terra','astra'){\n"
                      "  $row[$t]=try{(Resolve-CodexModelTier -Tier $t -PythonExe $args[0]).Model}catch{''} }; $row }\n"
                      + _setup_pin_code() + _ps_function(SETUP_SCRIPT, "Get-CodexLaneModels")
                      + "$verify=foreach($p in $paths){ Get-CodexLaneModels -Python $args[0] -Resolver $p }\n"
                      "[IO.File]::WriteAllText($args[2], (ConvertTo-Json -Depth 5 @{lane=@($lane); verify=@($verify)}))\n", encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), sys.executable, str(tmp_path / "paths.json"), str(tmp_path / "out.json")],
                       env={k: v for k, v in os.environ.items() if k != "MLV_CODEX_MODELS_CACHE"}, text=True, capture_output=True, timeout=240)
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads((tmp_path / "out.json").read_text(encoding="utf-8-sig")); taken = set()
    assert len(got["lane"]) == len(got["verify"]) == len(rounds)
    for says, lane, verify in zip(rounds, got["lane"], got["verify"]):
        for tier, name in says.items():
            assert verify[tier]["Version"] == lane[tier], (name, lane[tier], verify[tier])
            assert bool(verify[tier]["Unverified"]) is (lane[tier] == ""), (name, verify[tier])
            if lane[tier]: taken.add(name)
    assert taken == {"normal", "no-spaces", "line-feeds", "blank-4096", "blank-4097", "blank-long"}, taken


def test_workstation_check_judges_the_error_text_by_json_white_space_at_any_length(tmp_path):
    # r36 (sol r35 1). The oracle: with -NoStderr an answer counts when stripping JSON's four white-space characters leaves nothing of the
    # error text, whatever its length. Without -NoStderr a text that names no version takes no answer back.
    rng = random.Random(36)
    texts = [""]
    for size in (1, 2, 4095, 4096, 4097, 4098, 8192, 65535, 65536, 65537, 200000):
        blank = "".join(rng.choice(" \t\r\n") for _ in range(size))
        texts += [blank, " " * size]
        for other in ("x", "\x0b", "\x0c", "\xa0", "\u3000", "\x00"):
            for at in {0, min(4095, size - 1), min(4096, size - 1), size - 1, rng.randrange(size)}:
                texts.append(blank[:at] + other + blank[at + 1:])
    cases = [[30, text, clean] for text in texts for clean in (True, False)]
    body = ("$script:bounded=$true\nfunction Invoke-GitTraceScrubbed {param($b) & $b}\n" + _fake_time(_ps_function(SETUP_SCRIPT, "Get-CodexCmdVersion"))
            + "$out=foreach($c in (Get-Content -LiteralPath $args[0] -Raw | ConvertFrom-Json)){\n"
            "  $script:now=0.0; $script:errText=$c[1]\n"
            "  $r=Get-CodexCmdVersion -Exe 'x' -TimeoutSec $c[0] -NoStderr:$c[2]; ,@($r.Version,$r.Unverified)\n}\n"
            "[IO.File]::WriteAllText($args[1], (ConvertTo-Json -InputObject @($out) -Depth 4 -Compress))\n")
    for (_, text, clean), (version, why) in zip(cases, _run_fake_time(tmp_path, body, cases)):
        good = not clean or not text.strip(" \t\r\n")
        assert version == ("1.0.0" if good else "") and (why == "") is good, (len(text), repr(text.strip(" \t\r\n")[:20]), clean, version, why)


def test_workstation_refuses_a_codex_pin_version_that_no_codex_can_report(tmp_path):
    # r36 (sol r35 2): -CodexPinVersion '' compared equal to the '' of a codex.cmd that is not there, so both callers said installed.
    # The script's own param block is bound, so nothing of the setup runs. The oracle: the pin's version form, on the whole text.
    values = ["", " ", "latest", "0.168", "0.168.0", "0.180.0", "1.2.3-alpha.4", "0.168.0\n", " 0.168.0", "0.168.0 ", "0.168.0;x", "0.168.0\\..", "v0.168.0", "0.168.0-"]
    rng = random.Random(36)
    values += ["".join(rng.choice(["0", "1", "12", ".", ".", "-", "a", "B", " ", "\n", "/"]) for _ in range(rng.randrange(1, 9))) for _ in range(200)]
    (tmp_path / "values.json").write_text(json.dumps(values), encoding="utf-8")
    driver = tmp_path / "driver.ps1"
    driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n"
                      "$ast=[System.Management.Automation.Language.Parser]::ParseFile($args[0],[ref]$null,[ref]$null)\n"
                      "$bind=[scriptblock]::Create($ast.ParamBlock.Extent.Text + \"`n`$CodexPinVersion\")\n"
                      "$out=foreach($v in (Get-Content -LiteralPath $args[1] -Raw | ConvertFrom-Json)){ $r=$null; try { $r=[string](& $bind -CodexPinVersion $v) } catch { }; ,@($r) }\n"
                      "[IO.File]::WriteAllText($args[2], (ConvertTo-Json -InputObject @{default=[string](& $bind); bound=@($out)} -Depth 4 -Compress))\n", encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(SETUP_SCRIPT), str(tmp_path / "values.json"), str(tmp_path / "out.json")],
                       text=True, capture_output=True, timeout=60)
    assert r.returncode == 0, (r.stdout, r.stderr)
    got = json.loads((tmp_path / "out.json").read_text(encoding="utf-8-sig"))
    assert re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", got["default"]), got["default"]
    assert len(got["bound"]) == len(values)
    for value, (bound,) in zip(values, got["bound"]):
        assert bound == (value if re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?", value) else None), (value, bound)


@pytest.mark.parametrize("case", ["normal", "sol-literal", "ok-false", "another-tier", "string-ok", "ok-and-error"])
def test_workstation_verify_takes_no_model_from_an_answer_that_a_lane_refuses(tmp_path, case):
    # The other three tiers answer well, and the pin lists all four models.
    resolver = _saying_resolver(tmp_path / "resolver", {t: case if t == "sol" else "normal" for t in CODEX_TIERS})
    pin = tmp_path / "pin.json"; pin.write_text(json.dumps(dict(GOOD_PIN, probedModels=["gpt-6.2-" + t for t in CODEX_TIERS])), encoding="utf-8")
    exe = tmp_path / "2.0.0" / "node_modules" / ".bin" / "codex.cmd"; exe.parent.mkdir(parents=True); exe.write_text(_launchable_codex(tmp_path), encoding="ascii")
    driver = tmp_path / "driver.ps1"
    driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n" + _setup_pin_code() + _ps_function(SETUP_SCRIPT, "Get-CodexLaneModels")
                      + "$m=Get-CodexLaneModels -Python $args[0] -Resolver $args[1]; Get-CodexLanePinReport -PinFile $args[2] -LanePinRoot $PSScriptRoot -Models $m | ConvertTo-Json -Compress\n", encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), sys.executable, str(resolver), str(pin)], text=True, capture_output=True, timeout=120)
    assert r.returncode == 0, (r.stdout, r.stderr)
    report = json.loads(r.stdout)
    assert report["Installed"] is (case == "normal"), report
    assert re.fullmatch(VERIFY_GOOD_LINE, report["Line"]) if case == "normal" else "not of [sol (current model not resolved) the resolver" in report["Line"], report
    assert case != "ok-and-error" or "says ok and also an error: cache-stale" in report["Line"], report
    assert case == "normal" or "(exit code 0): " in report["Line"], report  # r35
    # r28: what was measured, and who decides.
    assert re.search(r"codex\.cmd reported 2\.0\.0 in [0-9.]+ s; .*the launcher decides again for each lane", report["Line"]) and "-TimeoutSec 10 " in _ps_function(SETUP_SCRIPT, "Get-CodexLanePinReport"), report


@pytest.mark.parametrize("case", sorted(VERSION_CHILD))
@pytest.mark.parametrize("phase", ["packages-and-named-line", "tracked-pin-line"])
def test_workstation_never_takes_a_missing_answer_for_a_missing_install(tmp_path, phase, case):
    # r25 (sol 2): a real child behind codex.cmd, with the limit set to 6 s. The old check waited for as long as the child did.
    pid_file = tmp_path / "version-child.pid"; child = tmp_path / "child.ps1"
    child.write_text(_version_child(case, pid_file, "2.0.0"), encoding="ascii")
    exe = tmp_path / "codex-pin" / "2.0.0" / "node_modules" / ".bin" / "codex.cmd"
    exe.parent.mkdir(parents=True); exe.write_text(f'@"{PWSH}" -NoProfile -NonInteractive -File "{child}"\r\n', encoding="ascii")
    if phase == "tracked-pin-line":
        (tmp_path / "codex-pin.json").write_text(json.dumps(GOOD_PIN), encoding="utf-8")
        body = _setup_pin_code().replace("-TimeoutSec 10 ", "-TimeoutSec 6 ")
        body += _report_call("(Join-Path $args[0] 'codex-pin.json')", "(Join-Path $args[0] 'codex-pin')") + "\"$($r.Installed) $($r.Line)\"\n"
    else:
        body = _packages_pin_lines()
    driver = tmp_path / "driver.ps1"
    driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n" + body.replace("[int]$TimeoutSec = 30", "[int]$TimeoutSec = 6"), encoding="utf-8")
    code, log, alive = _run_to_file([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path)], tmp_path / "out.log", pid_file, 40)
    assert code == 0, (code, log)
    reason = "codex.cmd --version gave no answer within 6 s"
    if phase == "tracked-pin-line":
        assert log.startswith("False ") and "NOT VERIFIED" in log and reason in log, log
    else:
        assert "NPM" not in log, log
        assert "LOG codex pin 2.0.0 NOT VERIFIED, left as it is: " + reason in log, log
        assert "LOG codex lane pin 2.0.0 : NOT VERIFIED (" + reason in log, log
    # A process whose parents have all ended is in no tree any more, so nothing can end it: the check only stops waiting for it.
    assert alive is (case == "output-stays-open"), "a child that never answered must be ended with everything it started"


def _packages_pin_lines():
    # The two pin lines as they stand in the setup, with npm and the log replaced. $args[0] is the root that holds codex-pin.
    setup =SETUP_SCRIPT.read_text(encoding="utf-8").splitlines()
    first = next(i for i, l in enumerate(setup) if l.strip() == '$pinDir = Join-Path $MlvTmp "codex-pin\\$CodexPinVersion"')
    last = next(i for i in range(first, len(setup)) if setup[i].strip().startswith("} else { Write-Log \"present: codex pin"))
    named = [l for l in setup if l.strip().startswith('Write-Log "codex lane pin $CodexPinVersion :')]
    assert len(named) == 1
    names = [n for n in ("Invoke-GitTraceScrubbed", "Get-CodexCmdVersion") if "function %s {" % n in setup]
    return ("function Write-Log { param($m,$l) Write-Output \"LOG $m\" }\n"
            "function Invoke-Step { param($n,[scriptblock]$b) & $b }\n"
            "function Invoke-Native { param($Exe,$Arguments) [Console]::Out.WriteLine('NPM ' + ($Arguments -join ' ')); 0 }\n"
            + "".join(_ps_function(SETUP_SCRIPT, n) for n in names)
            + "$MlvTmp=$args[0]; $CodexPinVersion='2.0.0'\n" + "\n".join(setup[first:last + 1] + named) + "\n")


@pytest.mark.parametrize("case", sorted(CODEX_CMD_ANSWERS))
def test_workstation_packages_and_the_named_pin_line_read_the_installed_version(tmp_path, case):
    exe = tmp_path / "codex-pin" / "2.0.0" / "node_modules" / ".bin" / "codex.cmd"
    exe.parent.mkdir(parents=True); exe.write_text(CODEX_CMD_ANSWERS[case], encoding="ascii")
    driver = tmp_path / "driver.ps1"
    driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n" + _packages_pin_lines(), encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path)], text=True, capture_output=True, timeout=60)
    assert r.returncode == 0, (r.stdout, r.stderr)
    good = case.startswith("installed")
    assert ("LOG present: codex pin 2.0.0\n" in r.stdout) is good, r.stdout
    # r27 (sol 4): a codex.cmd that fails or names no version is there, so nothing is installed over it.
    unverified = {"fails": "codex.cmd --version gave no usable answer (exit code 3) codex-cli 2.0.0", "no-answer": "codex.cmd --version gave no usable answer (exit code 0)",
                  "two-versions": "codex.cmd --version gave no usable answer (exit code 0) codex-cli 2.0.0 codex-cli 1.0.0",
                  "not-a-version": "codex.cmd --version gave no usable answer (exit code 0) codex-cli unknown",
                  "two-streams": "codex.cmd --version gave an ambiguous answer (exit code 0): 2.0.0 in its output and 1.0.0 in its error text",
                  "two-streams-older-first": "codex.cmd --version gave an ambiguous answer (exit code 0): 1.0.0 in its output and 2.0.0 in its error text"}.get(case)
    assert ("@openai/codex@2.0.0" in r.stdout) is (case == "older-version-in-the-folder"), r.stdout
    if unverified:
        assert "LOG codex pin 2.0.0 NOT VERIFIED, left as it is: %s\n" % unverified in r.stdout and "LOG codex lane pin 2.0.0 : NOT VERIFIED (%s)" % unverified in r.stdout, r.stdout
    else:
        assert ("LOG codex lane pin 2.0.0 : %s" % good) in r.stdout, r.stdout


@pytest.mark.parametrize("case,reason", [("exit-1-with-error-text", "gave no usable answer (exit code 1) Error: spawn codex.exe EACCES"), ("exit-0-without-a-version", "gave no usable answer (exit code 0) hello"),
                                         ("check-throws", "could not be started or read: Access is denied"), ("a-folder", "could not be started or read: "), ("not-there", None)])
def test_workstation_packages_installs_only_where_no_codex_is(tmp_path, case, reason):
    # r27 (sol 4): the wrapper started, its native program did not, and Packages went on to npm.
    text = {"exit-1-with-error-text": "@echo off\r\necho Error: spawn codex.exe EACCES 1>&2\r\nexit /b 1\r\n", "exit-0-without-a-version": "@echo hello\r\n", "check-throws": "@echo codex-cli 2.0.0\r\n"}.get(case)
    exe = tmp_path / "codex-pin" / "2.0.0" / "node_modules" / ".bin" / "codex.cmd"; exe.parent.mkdir(parents=True)
    if text: exe.write_text(text, encoding="ascii")
    if case == "a-folder": exe.mkdir()  # r35
    denied = "function Test-Path { throw [UnauthorizedAccessException]::new('Access is denied') }\n" if case == "check-throws" else ""
    driver = tmp_path / "driver.ps1"; driver.write_text("$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest\n" + denied + _packages_pin_lines(), encoding="utf-8")
    r = subprocess.run([PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(tmp_path)], text=True, capture_output=True, timeout=60)
    assert r.returncode == 0, (r.stdout, r.stderr)
    assert ("NPM install" in r.stdout) is (reason is None), r.stdout
    want = ["LOG codex lane pin 2.0.0 : False"] if reason is None else ["LOG codex pin 2.0.0 NOT VERIFIED, left as it is: codex.cmd --version " + reason, "LOG codex lane pin 2.0.0 : NOT VERIFIED (codex.cmd --version " + reason]
    assert all(line in r.stdout for line in want), r.stdout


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
      foreach($x in @('-NoProfile','-NonInteractive','-Command',"Set-Content -LiteralPath '$env:MLV_FAKE_CODEX_ORPHAN_PID' -Value `$PID; Start-Sleep -Seconds 120")){[void]$psi.ArgumentList.Add($x)}
      [void][System.Diagnostics.Process]::Start($psi)
      $end=(Get-Date).AddSeconds(30); while(-not (Test-Path -LiteralPath $env:MLV_FAKE_CODEX_ORPHAN_PID) -and (Get-Date) -lt $end){Start-Sleep -Milliseconds 100}
      exit 77
    }
  }
  exit 98
}
if($a[0] -eq 'mcp'){[Console]::Out.Write('[]'); exit 0}
if($a[0] -eq 'exec'){
  $nonce=[regex]::Match([Console]::In.ReadToEnd(),'PINPROBE[0-9a-f]+').Value
  Set-Content -LiteralPath $a[[array]::IndexOf($a,'-o')+1] -Value $nonce
  if($env:MLV_FAKE_CODEX_BLIND_MODEL -and $a[[array]::IndexOf($a,'-m')+1] -ceq $env:MLV_FAKE_CODEX_BLIND_MODEL){
    # a pinned CLI that cannot run this model: the exec is rejected, no shell command ever succeeds
    [Console]::Error.WriteLine('Failed to create unified exec process'); exit 0
  }
  [Console]::Error.WriteLine('exec'); [Console]::Error.WriteLine(' succeeded in 5ms:'); [Console]::Out.Write("$nonce`n"); exit 0
}
exit 99
'''


def _promote(tmp_path, write_mode, extra_env=None, probe_timeout=60, timeout=120, model="fake-model", extra_args=(), promoter=None):
    pin_root = tmp_path / "pin-root"; bin_dir = pin_root / PIN_VERSION / "node_modules" / ".bin"
    bin_dir.mkdir(parents=True)
    fake = tmp_path / "fake-codex.ps1"; fake.write_text(FAKE_CODEX_PS1, encoding="ascii")
    # exit 77 = "stay alive": the shim then sleeps so the promoter's probe timeout fires
    (bin_dir / "codex.cmd").write_text(
        "@echo off\r\n"
        f'"{PWSH}" -NoProfile -NonInteractive -File "{fake}" %*\r\n'
        f'if errorlevel 77 if not errorlevel 78 "{PWSH}" -NoProfile -NonInteractive -Command "Start-Sleep -Seconds 120"\r\n'
        "exit /b %errorlevel%\r\n", encoding="ascii")
    work = tmp_path / "work"; work.mkdir(); ev = tmp_path / "evidence"; pin_file = tmp_path / "codex-pin.json"
    env = dict(os.environ); env.update(extra_env or {})
    env.update(MLV_FAKE_CODEX_VERSION=PIN_VERSION, MLV_FAKE_CODEX_WRITE=write_mode,
               MLV_FAKE_CODEX_ORPHAN_PID=str(tmp_path / "orphan.pid"))
    cmd = [PWSH, "-NoProfile", "-NonInteractive", "-File", str(promoter or PROMOTER), "-Version", PIN_VERSION,
           "-PinRoot", str(pin_root), "-PinFile", str(pin_file), "-WorkDir", str(work), "-EvidenceDir", str(ev),
           "-WindowsSandbox", "elevated", "-ProbeTimeoutSec", str(probe_timeout)]
    if model:
        cmd += ["-Model", model]
    cmd += list(extra_args)
    # Files, not pipes: an orphan that inherited the promoter's handles must not hold the test's own
    # capture open (only the promoter's exit is under test).
    out = tmp_path / "promote.out.txt"; orphan = tmp_path / "orphan.pid"
    started = time.monotonic()
    try:
        with open(out, "wb") as f:
            r = subprocess.run(cmd, env=env, stdout=f, stderr=subprocess.STDOUT, timeout=timeout)
    finally:
        if orphan.exists():
            subprocess.run(["taskkill", "/F", "/PID", orphan.read_text(encoding="utf-8-sig").strip()],
                           capture_output=True, check=False)
    elapsed = time.monotonic() - started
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


def test_codex_pin_promoter_probes_its_default_tiers_and_records_each_model(tmp_path):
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


@pytest.mark.parametrize("fraction", ["", ".5", ".7072559", ".707255900"])
def test_codex_pin_promoter_keeps_the_catalogue_stamp_text_exactly(tmp_path, fraction):
    # LANE-MODEL-CURRENCY-SOL-6-2-1: a real pin once recorded '12/04/2026 03:25:08' as its catalogue stamp.
    stamp = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime()) + fraction + "Z"
    cache = tmp_path / "promoter-models-cache.json"
    write_codex_models_cache(cache, ("gpt-6-sol",), fetched_at=stamp)
    code, log, ev, step, pin, _ = _promote(tmp_path, "deny", model=None,
                                           extra_args=["-ModelsCache", str(cache), "-Tiers", "sol"])
    assert code == 0, log
    assert json.loads(pin.read_text(encoding="utf-8"))["modelsFetchedAt"] == stamp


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
    subprocess.run([PWSH,"-NoProfile","-NonInteractive","-Command",
                     f"Stop-Process -Id {int(owner_pid)} -Force -ErrorAction SilentlyContinue"],
                    timeout=PWSH_PROBE_TIMEOUT_SEC, check=False)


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
    subprocess.run([PWSH,"-NoProfile","-NonInteractive","-Command",
                     f"Stop-Process -Id {int(owner_pid)} -Force -ErrorAction SilentlyContinue"],
                    timeout=PWSH_PROBE_TIMEOUT_SEC, check=False)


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
        old = "\n$sw.Start()\n"
        assert text.count(old) == 1
        text = text.replace(old, "\n$sw = [pscustomobject]@{Elapsed=[timespan]::FromMilliseconds(%d)}\n$sw | Add-Member ScriptMethod Stop {}\n" % elapsed_ms)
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
