# Bounded model processes

`tools/coordination/Invoke-Lane.ps1` starts each Claude CLI beneath an inert
PowerShell host. The launcher assigns that host to a Windows job with
`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` before sending provider configuration.
Claude and its descendants inherit the job. Losing the launcher closes its
job handle and terminates those descendants. Assignment failure starts no
provider and terminates the inert host.

The launcher writes a `running`, incomplete receipt with process identities
before delivering the prompt. Normal completion replaces it atomically. If
the launcher is forcibly terminated, the receipt remains incomplete; it cannot
prove delivery or zero spend. Receipt I/O failures do not retain the job.
Setup, startup and provider execution share one monotonic timeout budget. The
UTC deadline projects that budget from the same initial start time; the stopwatch
enforces it. An exhausted setup budget prevents the host or provider from starting.

Every Claude lane receives
`--disallowedTools Agent,Task,Monitor,ScheduleWakeup,CronCreate,CronDelete,RemoteTrigger,Workflow,TaskCreate`
(LANE-NO-BACKGROUND-END-TURN-1): a headless lane has no later turn, so a
tool that promises one (background jobs, a scheduled wakeup, a cron entry, a remote
trigger) leaves the work stranded exactly like the built-in nested-agent tools this
deny list already blocked. The same list (`$DENIED_TOOLS` /
`$DENIED_TOOLS_DISPLAY` in `tools/coordination/Invoke-Lane.ps1`) is checked at
pre-reservation, so an editing allowlist containing ANY of the nine denied tools is
rejected before reservation, not only `Agent`/`Task`. Claude-CLI-only
(codex has no equivalent, and keeps its previous behaviour). This blocks
the CLI's own tool surface only; `Bash`'s `run_in_background` parameter
cannot be reached this way -- it is a parameter of the `Bash` tool, not a
separate tool name, and editing lanes need `Bash` itself. Round 2 (hub
ruling) removed a `CLAUDE_CODE_DISABLE_BACKGROUND_TASKS` child-environment
flag that stood here through round 1: `docs/never-authorized.json` NA-3
prohibits assigning ANY `CLAUDE_CODE_*` variable, and widening that rule is
an authority change the hub will not make. This PR adds no
`ANTHROPIC_`/`OPENAI_`/`CLAUDE_CODE_` assignment; the pre-existing
`CLAUDE_CODE_EFFORT_LEVEL` assignment (8ad69168, 2026-09-07, previously
reviewed) stays out of scope, tracked under NA3-CHILD-ENV-SCOPE-1.

**Blocking `run_in_background` (round 6, swarm ruling; matcher, fail-closed
protocol, launch self-test and hook-copy tamper detection added round 7;
registered in EXEC FORM since round 13; interpreter tamper detection added
round 14).** Every Claude-engine lane -- read-only and editing alike --
receives a per-run `--settings` JSON beside its receipt
(`<lane>-NNN.settings.json`) registering a `PreToolUse` hook on the
`Bash|PowerShell` matcher (round 7: widened from `Bash` alone -- `PowerShell`
carries the same parameter and is granted to every editing lane by
`docs/Start-EditingLane.ps1`). The hook script,
`tools/coordination/lane-no-background.py`, is copied into this run's
already-reserved, board-rooted slot (`<lane>-NNN.lane-no-background.py`,
beside the receipt under `.claude-state/fleet-runs` -- an NA-2 protected
tail no lane can write to) before argv is built, and registered by that
copy's path -- never a path inside the lane's own writable worktree (round
7, sol major 3; `docs/Start-EditingLane.ps1` runs `Invoke-Lane.ps1` FROM
`$WorkDir`, inside that worktree, for every editing lane). The copy is
hashed (`sha256`) immediately.

**Registered in EXEC FORM (round 13), which removes the shell entirely
rather than proving it.** Rounds 8-12 self-tested shell CANDIDATES, because
a shell-form `command` (a bare string, no `args`) hands the executable
choice to Claude Code's own, undocumented shell auto-detection, and each
closed hole (a WSL stub on PATH, PATH precedence, an inherited
`CLAUDE_CODE_GIT_BASH_PATH`) left the shape of one more behind it. Per the
vendor docs (code.claude.com/docs/en/hooks, "Exec form and shell form" /
"Command hook fields", fetched 2026-09-22), exec form (`args` present) has
Claude Code resolve `command` as an executable and spawn it directly with
`args` as the argument vector, no shell involved, `shell` ignored once
`args` is set. The hook is registered as `{"type": "command", "command":
"<resolved python.exe>", "args": ["<hook copy path>"]}` -- no command
STRING, no `shell` field -- so there is no auto-detection left to out-guess
and no candidate list to enumerate. Rounds 8-12's shell-selection machinery
(all-candidates resolver, Git Bash/PowerShell resolvers, per-shell-kind
self-test loop, `$hookCommand` string builders, the `MLV_GIT_BASH`/
`MLV_LANE_POWERSHELL_EXE` overrides and their fixture tests) is DELETED,
not disabled.

**The INTERPRETER (`command` in exec form) is still resolved at runtime.**
`$PYTHON_EXE` comes from `Resolve-LaneExecutable`: an authoritative override
(`MLV_LANE_PYTHON_EXE`, test/operator use only), then curated known install
locations, then `PATH` as a last resort -- the order round 9 established
after a dev-machine-only pin broke hosted CI. No interpreter resolving
refuses the launch before a hook is registered
(`background-gate-interpreter-not-found`) -- an unrunnable command denies
nothing.

**The self-test is exact, not a candidate proof.** With no shell in the
path, it invokes `& $PYTHON_EXE $hookCopyPath` through PowerShell's call
operator with an ARGUMENT ARRAY -- the identical spawn exec form itself
performs -- fed the synthetic deny payload on stdin. Round 11's finding
survives: exit 2 alone is not proof the hook denied THIS payload (Python
itself exits 2 for a missing script path), so the self-test also requires
the hook's own deny-reason text (`"headless lane"`) in the captured output,
plus a positive control (same call, non-background payload, required
ALLOWED) before trusting it. Failure refuses the launch
(`background-gate-selftest-failed`, naming the captured exit code and
output). The receipt's `authority` block records
`backgroundGateInterpreterPath`/`-Source` and `backgroundGateForm: 'exec'` --
replacing round 9-12's now-meaningless `backgroundGateShellKind`/`-Path`/
`-Source`/`-ValidatedCandidates`.

**Tamper detection covers BOTH the hook copy and the interpreter (round 14
added the interpreter half) -- the same check, run twice.** Each is hashed
once, when first proven to deny (the hook copy right after it is written,
before the self-test; the interpreter right before the self-test, off the
exact bytes that self-test runs), then re-hashed after the provider exits.
A mismatch, or either file going missing, overwrites
`authority.backgroundGate` to `'background-gate-tampered'` with
`backgroundGateTamperDetail` naming which fired (both append rather than
overwrite, like `workEvidence.reason` elsewhere). The interpreter's launch
hash is `backgroundGateInterpreterSha256`, parallel to the hook copy's
`backgroundHookSha256`. Round 14 reuses this SAME tampered state for the
interpreter rather than a softer third "unverified" state -- a mismatch and
a missing file both mean this run's launch-time proof no longer describes
what ran. **Exactly two points in time, launch and exit, never
continuous:** a mid-run rewrite RESTORED before the provider exits leaves
both hashes matching, recording no tamper despite the gate being provably
absent meanwhile. Neither check covers a rewrite of the WORKTREE'S SOURCE
copy of `lane-no-background.py`, of `Invoke-Lane.ps1` itself, or of the
interpreter's install location before it is ever resolved and hashed.

**`authority.windowsSandbox` gets the same post-run overwrite for codex
lanes (CODEX-UNELEVATED-OVERRIDE-ACK-1).** At launch it records the
REQUESTED Windows sandbox (`elevated`, `unelevated` or `default`; see the
egress section below). A codex build that does not know the
`windows.sandbox` key accepts the `-c` override with exit 0, warns
"Codex is ignoring N unrecognized configuration setting(s)" with an
indented `` `windows.sandbox` is ignored `` line (or `` `windows` ``), and
runs on its own default sandbox. When codex's stderr preamble (before its
first `codex` turn line, with the echoed prompt skipped by position)
carries that line, the receipt overwrites `authority.windowsSandbox` to
`'requested-<mode>-ignored-by-codex'` and quotes the line in
`windowsSandboxIgnoredDetail`. A receipt never claims a mode the binary
refused. The echo is the span right after codex's `user` marker line, cut
once; it is never removed as a substring, because prompt text such as
`windows.sandbox` also occurs inside the genuine warning (r2, sol r1).
Without a `user` marker, a line-aligned copy of the whole prompt is cut
only when two copies exist, so a lone copy is still read as evidence.
Guard: the `test_codex_receipt_*_windows_sandbox_*` and
`test_codex_receipt_keeps_genuine_ignored_evidence_*` rows in
`tests/coordination/test_lane_containment.py`.

**Known gap, not yet closed:** NA-10 would be the natural place to guard
the two script sources as gate tails a lane may write only at the board
venue, but `mlv-never-authorized.py` is itself one of NA-10's guarded
tails, so a lane-worktree session cannot make that edit; filed as card
NA10-LANE-NO-BACKGROUND-TAIL-1, not done here.

**The deny-reason substring is a hand-synchronized literal.** `"headless
lane"` is load-bearing in `lane-no-background.py`'s `DENY_REASON` and
`Invoke-Lane.ps1`'s `$backgroundGateExpectedDenySubstring` -- the ONE other
site it must stay in sync with (round 12 also named this test file's own
`_bash_candidate_runs_the_hook` helper as a third site, deleted round 13
with the rest of the shell-candidate machinery it classified). `DENY_REASON`
carries a comment naming that one remaining site, corrected round 14 after
it drifted to still cite the deleted helper and a since-renamed test --
the same drift the comment exists to prevent.
`test_deny_reason_substring_matches_launcher_selftest` reads both literals,
runs the real hook against actual runtime stderr, and asserts the comment
names only the current, correct site.

The hook script reads the tool-call JSON on stdin and denies the call (exit 2,
one line on stderr -- the same fail-closed protocol
`tools/hooks/mlv-never-authorized.py` uses) whenever `tool_input.run_in_background`
is truthy, for ANY `tool_name` -- a tool-name-agnostic second gate beneath the
matcher, so a future tool carrying the same parameter is refused without a
second wiring change. Every other input allows silently (exit 0, no output).
**Fail-closed on the input itself:** missing/empty stdin, non-JSON stdin, a
non-object top-level JSON value, or a non-object `tool_input`, all DENY
(exit 2) -- a hook that cannot read its own input has no basis to conclude
the call is safe. Pure: no side effects, no network, no filesystem access
beyond stdin/stdout/stderr. The Read deny rules for the manifest-surface
paths stay conditional on `-AllowBulkReads`; the hook registration is
unconditional. Claude-CLI-only; Codex lanes get neither the settings file
nor the hook. The receipt's authority block records `backgroundGate =
'denied-by-settings-hook'`, `backgroundHookSha256` and
`backgroundGateInterpreterSha256` (each file's hash at launch,
proven-denying by the self-test) for every Claude lane.

Containment rests on three things, with a fourth filed and not yet landed:
the `--disallowedTools` deny list above; this settings-file hook, proven by
a launch-time self-test and checked for tamper after the run for both the
hook copy and the interpreter that runs it (the mechanism that actually
denies `run_in_background`); and the dirty-no-commit receipt below as an
after-the-fact backstop for anything reaching a background shell some other
route -- auto-backgrounding by the harness, if any, would not necessarily
carry the `run_in_background` flag this hook keys on. **Residual routes,
stated honestly:** a shell built-in that backgrounds work WITHOUT setting
`run_in_background` -- `Start-Job`, a trailing `&`, or `nohup ... &` inside
an otherwise-foreground call -- is invisible to this hook, which inspects
only the tool-call parameter, never the command text; such a job ends when
the command that started it returns control to the CLI turn, so it does
not survive past the lane's last turn the way `run_in_background: true`
does, but it is not covered by denial here. Arbitrary shell descendants
remain confined to the owning Windows job unless an independently
authorized external service starts them (see the job-object section
above); the job closes them, it does not prevent them from being started.

A receipt is also never marked `complete` (or state `ended-incomplete` is forced)
when an EDITING Claude lane's own worktree is still at the lane's starting sha and
carries tracked-file dirt the lane itself introduced; see
`workEvidence.reason: dirty-worktree-no-commit` in
`tools/coordination/Invoke-Lane.ps1`. **What this detects, precisely:** the check
snapshots a per-path content identity for every tracked (non-`??`) dirty path
before the child starts and compares it against the same snapshot after exit; a
path counts as lane-introduced if it is newly dirty or its content identity
changed, so pre-existing dirt never flips a receipt on its own, but a further
edit to an already-dirty tracked file does (a raw porcelain status line stays
textually identical across such a further edit; content identity per path
does not). That identity is `git hash-object -- <path>` of the working-tree
file itself (a `DELETED` marker when absent), not a hash of rendered `git
diff HEAD -- <path>` text -- diff rendering for a binary file collapses to
the fixed text `Binary files a/<path> and b/<path> differ` regardless of
which bytes are on disk, so hashing that text could not tell two different
binary edits apart; `hash-object` reports the identity of the bytes git
would actually commit. **What this does NOT detect:** background work that
changes no tracked file -- a build, a test run, a Bash job reading files or
writing only untracked scratch output -- leaves no trace here, regardless of
whether that work is still running when the lane's last turn ends. It
applies only to `-AllowEdits` Claude lanes -- a read-only lane can never
move HEAD by construction, so the check there would degenerate to "was the
surrounding checkout dirty," outside a review lane's control; Codex lanes
are excluded the same way. When the check fires it appends to any existing
`workEvidence.reason` rather than overwriting it, so a prior failure
classification (e.g. `subtype-error_max_turns`) is never masked.

**Fail-closed git capture (round 5).** Every `git` call this check makes
(`status --porcelain=v1 -z`, `hash-object` per dirty path) goes through
`Invoke-GitCaptureUtf8`, returning `{ok, stdout, exitCode, error}` instead of
a bare string -- a caller must check `.ok` before touching `.stdout`, so a
failed process start, output read, or non-zero git exit can never be
silently read back as `''`, which previously collided with git's own
genuine empty-and-successful output and made a git failure indistinguishable
from "nothing is dirty." If either the PRE-launch or POST-exit snapshot
cannot be taken, the receipt records `dirtyCheck: 'unavailable'` with
`dirtyCheckReason` naming which snapshot failed and why, and `workEvidence`
is left untouched -- never a false `ended-incomplete`, never a fallback
claim of `dirtyCheck: 'clean'`. `dirtyCheck` also records `'not-applicable'`
(gate did not apply, or HEAD moved) and `'clean'`/`'dirty'` for a check that
ran to completion. The pre-launch and post-exit `git rev-parse HEAD` calls
the gate's base/comparison shas come from go through the same
`Invoke-GitCaptureUtf8` and record `dirtyCheck: 'unavailable'` on failure
too, with `dirtyCheckReason` naming exactly which call failed and why,
rather than collapsing into the misleading `'not-applicable'`/`'HEAD moved'`
readings a falsy `$BaseSha` previously produced either way.

`-ReasoningEffort` explicitly overrides effort for one invocation. LANE-MODEL-CURRENCY-1
round 2 (owner ruling 2026-09-26: every lane runs at high effort): a REAL launch --
`$CLAUDE_EXE`/`$CODEX_EXE` unmodified from `Invoke-Lane.ps1`'s own definitions -- now
refuses any value other than `high` with a typed `lane-effort-must-be-high` failure (a
normal `failed` receipt, non-zero exit, before any provider process starts). The parameter
still parses `low`/`medium` syntactically; the disposable fixture below is the one place
that still passes them, because it replaces `$CLAUDE_EXE`/`$CODEX_EXE` with a fake shim and
so can never reach a real CLI regardless of the value -- it exists to prove the override
still reaches the child's effort configuration mechanically, not to license a real low-effort
launch. When `high` is what runs, Codex receives its normal reasoning configuration argument
and Claude receives `CLAUDE_CODE_EFFORT_LEVEL=high` in the child environment -- the same
pre-existing, out-of-scope-for-this-PR assignment tracked under
NA3-CHILD-ENV-SCOPE-1 above. The receipt records the effective effort; user settings
and the parent environment are unchanged. A Codex lane with no image continues through its
existing direct process path; the Windows job containment applies to Claude and to a Codex
lane that carries `-ImagePaths`.

**Image holds are released by job membership (VISUAL-JUDGE-TERRA-LANE-1 r13).** A Codex lane
with images starts an inert host, assigns it to a kill-on-close job, and only then tells it
what to run, so the child and every descendant are in the job. The child inherits the host's
stdout and stderr, so the lane's pipes stream as on the direct path. Before any hold is
released, on the completion, timeout and throwing paths alike, the lane terminates the job
whether or not the direct process has exited, and waits for the job to report no live member.
The receipt's `imageHoldRelease` records the outcome:

- `released`: the holds were closed with no possible reader left. Either the job reported no
  live member, or no reader was ever started.
- `uncertain:kill-failed`, `uncertain:wait-timeout`, `uncertain:tree-unreadable`: the readers
  are not known to be gone. The holds stay open until the lane process exits, the lane fails
  with `image-hold-uncertain:<cause>`, and every image reports `consumedVerified=false`.

Limit: a process created outside the job's inheritance, such as one started through the
Secondary Logon service under another account, is not a job member, so `released` makes no
claim about it. Whether Codex's elevated sandbox starts its tools that way is not measured here.

**A Codex lane with no image has no job (VISUAL-JUDGE-TERRA-LANE-1 r14).** When its launch path
throws with a child started, for example because the stdin write fails, the lane tree-kills
the child and waits for each process it saw before the kill. The wait is on the lane's own
stopwatch. It is bounded at 15 s, or by what is left of the lane's budget, with a 5 s floor.

A process snapshot only names pids, and a pid can change hands before it is opened. So a
candidate is killed only after the parent read from its own handle matches the parent being
walked, and it does not read older than that parent (r15). A process whose parent does not match
is left alone. The reads use a handle with only `PROCESS_QUERY_LIMITED_INFORMATION`, and that
handle stays open until the member's own handle, the one the kill and the wait use, is open, so
the pid cannot change hands in between (CONTAINMENT-KID-READ-ACCESS-DENIED-1). Before that fix the
reads went through `Process.Handle`, which asks for `PROCESS_ALL_ACCESS`. Hosted CI read
`ancestry-unreadable:kid-read:5` (PR 420 job 128859524832, PR 766 job 128492230194, PR 775 job
128881183190). The process it read is UNKNOWN: no receipt or log names it. One possible
mechanism, shown only by an injected test: a protected process refuses `PROCESS_ALL_ACCESS` with 5,
even to an elevated, debug-privileged account, and every Windows host keeps some whose parent pid is
free (csrss, wininit: their smss instance has exited), so a lane process handed that recycled pid
can have one listed under it. The tests model that refusal with a seam at the walk's one candidate
open, because on an elevated host a process DACL does not bind a reader whose SeDebugPrivilege .NET
enabled (r2: hosted run 42538300582 read `killed` where a no-grant DACL was meant to refuse). A candidate whose
kernel process number (`ProcessSequenceNumber`, which follows creation order whatever the clock
does) is below its parent's existed before that parent, so it is not its child: it is left alone
and adds no uncertainty. When either number cannot be read, this rule says nothing. The receipt's
`codexDirectChildStop` is present only in this case:

- `killed`: the child and every descendant shown to be in the tree before the kill were each seen
  to exit in time.
- `uncertain:already-exited`: the child had already exited, so its descendants cannot be
  reached. They are not known to be gone, and this is never a clean stop.
- `uncertain:kill-failed`, `uncertain:wait-timeout`, `uncertain:tree-unreadable`: the child or a
  descendant may still be alive.
- `uncertain:ancestry-unreadable:<site>:<code>`: a candidate or a parent could not be read, so it
  was not killed by the lane's own loop. `<site>` is `parent-read` (the parent's creation time),
  `kid-open` (opening the candidate by pid) or `kid-read` (the query-limited open, its parent pid or
  creation time, or a member's own handle), and `<code>` is the error code of the failed read: a
  Win32 error for `parent-read`, `kid-open`, the opens and the creation-time read of `kid-read` (5 is
  access denied), but the raw signed NTSTATUS for the parent-pid read of `kid-read`
  (`NtQueryInformationProcess`; access denied is -1073741790, 0xC0000022). The outcome is the same
  for every site and code; the suffix only says which read failed. A process that refuses even the
  query-limited open still reads `kid-read:5` and is still not killed.
- `uncertain:older-than-parent`: the parent matches and the child reads older by the clock, and the
  kernel's process numbers do not show it was created first (they were unread, or they put it after
  the parent). A backward clock step and a reused parent pid can then look the same, so it was not
  killed by the lane's own loop, and it may still be alive.
- `uncertain:descendant-unreachable`: the snapshot saw a process under a pid whose holder has
  since gone, so that process cannot be shown to be in the tree, or to be gone.

Every `uncertain:` value also adds `codex-direct-child-uncertain:<cause>` to the receipt's
`failure`. Non-promises: this path has no job, so `killed` makes no claim about a descendant
whose parent had already exited before the snapshot, or one started outside the tree (the limit
above), or one started after the snapshot. The root's own `Kill($true)` is the runtime's walk, not
this check: the runtime requires the child's local start time to be later than the parent's, so
it can miss a child, and what it kills is not checked here. A candidate that reads younger than a
parent whose pid was reused, because the clock stepped back between the two, cannot be told from a
real child and would be killed. The lane's timeout path keeps its older tree kill, whose failure
is not recorded.

**An argument carrying a NUL is refused before launch (`argv-nul-refused`, r15).** CreateProcess
reads its command line up to the first NUL, so one would drop every argument after it, including
the sandbox flag, the MCP disables and the deny list, while the receipt recorded them. This holds
for both engines. `pwsh -File` cannot carry a NUL; a caller using the call operator can.

**A lone surrogate is refused before launch (`lone-surrogate-refused`, r16).** The image host's
frame encodes with a replacement fallback, so a lone surrogate became U+FFFD, which names a
different path: the child read the other directory's file while the held snapshot verified. The
lane refuses one in `-RunDir`, `-WorkDir` and `-ImagePaths` before it does any run-dir work, and in
the program and argv at the codex launch bound. Limits: this guards a caller using the call
operator. `pwsh -File` replaces a lone surrogate with U+FFFD before the script runs (measured), so
that caller's lane runs on the U+FFFD path, which is well formed and cannot be told from one named
on purpose. The refusal is at these entry points only; the other encoders are not changed.

**Sidecar cleanup trusts the run dir (limit, not defended).** Before launch the lane deletes stale
sidecars from its own slot by path, with no directory identity check. A process running as the same
user that retargets the run dir during the cleanup can redirect the delete at another directory's
sidecars. The hub rules this a same-trust-domain limit.

Run the real Windows fixture suite with:

```powershell
py -3 -m pytest -q tests/coordination/test_lane_containment.py
```

Disposable fake providers exercise argv, stdin, JSON, effort, normal
completion, startup/execution deadlines, parent loss, assignment failure, and
receipt write failure. Cleanup targets fixture-owned process identities only.
These tests run in the existing Windows coordination check and invoke no
model or network service. Provider lifecycle completion is not card
acceptance: tests, commit, independent review, merge and target verification
remain separate gates.

Read-only Claude lanes receive a model-visible capability notice through the
supported `--append-system-prompt` argument, stating that only Read, Grep and
Glob are permitted, directing reviews to hub-exported evidence, and
prohibiting retrying unavailable shells. The receipt records the exact
notice. User prompt bytes remain unchanged; the notice informs the model,
while the existing permission allowlist and Agent/Task deny still enforce
tool permissions. The hub must export any required Git diff or hosted
evidence before starting such a review.

The production dispatcher must use the reviewed launcher revision and the
applicable updated execution-control receipt before resuming editing
dispatch. This change does not enable the workstream loop or rewrite
historical receipts.

### Network egress under the read-only codex sandbox (pinned elevated, unelevated fallback)

Which mode a read-only codex key lane really runs is decided in
`Invoke-Lane.ps1` (`$windowsSandbox`): when the codex pin is in force
(`pinState=PINNED`) it is the pin's mode, `windowsSandbox` in
`tools/coordination/codex-pin.json` (`elevated` for 0.168.0); the
**unelevated** mode (PR #329) is only the fallback for a lane that is not
pinned (including `PIN_MODEL_UNPROBED`: the pin's `probedModels` do not list
the lane's resolved model, so the global CLI runs it). That is the REQUESTED mode; a codex build that ignores the key
leaves `authority.windowsSandbox` reading
`requested-<mode>-ignored-by-codex` instead (see the tamper paragraph
above), and that lane ran codex's default sandbox, which is neither column of
the table below. Both modes were measured on codex-cli 0.168.0, the pinned
build, on 2026-12-05 (LANE-MODEL-CURRENCY-SOL-6-2-1 r7, CoS #998 G3), one
Windows host, example.com only, nothing uploaded, through `codex sandbox -c
'windows.sandbox="<mode>"' -P ':read-only' -- pwsh ...` (the pinned install's
own `codex.js`) with the same script run outside any sandbox as the control,
in the same minute. Every cell and both verdicts match the first measurement,
on codex-cli 0.160.1 (2026-10-10); the one change is the unelevated
sandbox's PowerShell language mode (see the unelevated reading). Before the
first measurement the risk was only inferred.

Verdicts: the **elevated** mode (CODEX-ELEVATED-EGRESS-PROBE-1, 2026-10-10,
re-measured on 0.168.0 2026-12-05; the live mode for pinned lanes) is
**EGRESS_BLOCKED for TCP and HTTP(S)**; the **unelevated** mode
(CODEX-UNELEVATED-EGRESS-PROBE-1, 2026-10-10, re-measured on 0.168.0
2026-12-05; the fallback) is **EGRESS_OPEN**.

| Probe | Unsandboxed control | Elevated read-only (pin mode) | Unelevated read-only (fallback) |
|---|---|---|---|
| DNS resolve | OK | OK (A records returned) | OK (A records returned) |
| TCP 443 connect | OK | BLOCKED (`TcpTestSucceeded=False`; on 0.160.1 the connect failed with "Bad access"; the HTTPS curl probes on 0.168.0 failed in about 20 ms with "Could not connect to server", the timing the TCP probe itself did not record) | OK (`TcpTestSucceeded=True`) |
| HTTPS GET, default client | 200 | BLOCKED (curl exit 7); no proxy variables are injected | fails: `HTTP(S)_PROXY`/`ALL_PROXY` are set to `http://127.0.0.1:9` inside the sandbox (control: empty) and nothing listens there |
| HTTPS GET, proxy bypassed (`curl --noproxy "*"`) | 200 | BLOCKED (curl exit 7) | fails locally: schannel `SEC_E_NO_CREDENTIALS` under the restricted token, not a network block |
| HTTP GET :80, proxy bypassed | 200 | BLOCKED (curl exit 7) | 200 |

Reading, elevated: the child runs as the local account
`codexsandboxoffline` and every TCP connect (IPv4 and IPv6, port 80 and 443)
is refused at the network layer, with no injected proxy, in the same minute
the unsandboxed control got 200. DNS resolution still works, so a DNS-query
side channel is not excluded; only example.com was queried, so whether
arbitrary names resolve is not measured. The elevated sandbox also runs
PowerShell in FullLanguage mode.

Reading, unelevated: the only network brake is the injected dead-proxy
environment, which stops clients that honour proxy variables and nothing
else. A raw socket or a client that ignores them reaches the internet, in
cleartext at least; do not treat an unelevated read-only codex lane as
network-isolated, and do not put a secret in its prompt, environment or
readable files on the expectation that it cannot leave the host. On
codex-cli 0.160.1 the sandboxed PowerShell ran in ConstrainedLanguage mode,
so .NET method calls inside such a lane shell were refused; on 0.168.0 it
runs in FullLanguage mode (as the account that started codex), so that
brake is gone too. Cmdlets and native executables run in both. The elevated
sandbox failed exec on this host when #329 was written (os error 32); it
started and ran both probes on 2026-10-10 and on 2026-12-05.

Receipts, local only: `.claude-state/fleet-runs/lane-CODEX-ELEVATED-EGRESS-PROBE-1-r1-20261010T1315Z/egress-sandbox-elevated-read-only.txt`
and `.claude-state/fleet-runs/lane-CODEX-UNELEVATED-EGRESS-PROBE-1-r1-20261010T0915Z/egress-*.txt` (0.160.1);
`.claude-state/fleet-runs/lane-LANE-MODEL-CURRENCY-SOL-6-2-1-r7-20261205T1155Z/egress-{control,elevated,unelevated}.txt`
and `egress-probe.ps1` (0.168.0, PC-MINI3).

Guard: none yet (measurement card; D-02 catalogue row). Any sentence here
that names the live sandbox mode must match `windowsSandbox` in
`tools/coordination/codex-pin.json` and the pin branch in `Invoke-Lane.ps1`
at the same revision. A follow-up card should decide whether the unelevated
fallback and the open DNS channel justify a real block; these measurements are
the input to that decision, not a fix.

## Lane worktree retirement at lane exit

`-RetireWorktree` retires the lane's own worktree through the SAFE gate in
`tools/coordination/Retire-LaneWorktree.ps1`, but that runs before the lane's PR
merges, so the gate answers `unmerged`. Since DISK-MERGED-WORKTREE-SWEEP-1 every
`Invoke-Lane.ps1` exit also runs `Invoke-SweepMergedLaneWorktrees`, which re-asks the
same gate about every OTHER linked worktree under `-WorktreeSweepRoot` (default
`C:\mlvtmp`), so merged ones disappear and disk use is bounded by the unmerged ones.
It is ON BY DEFAULT; pass `-NoWorktreeSweep` to opt out. It skips worktrees idle for
less than six hours, stops after a 180 s budget, never throws, and records its
outcome as `worktreeSweep` in the receipt.

The sweep visits the least-recently-examined worktree first (DISK-SWEEP-FAIR-ORDER-1).
After the gate returns for a worktree that was not retired, the sweep writes a UTC
timestamp into `mlv-sweep-examined` in that worktree's git admin dir
(`<common>\worktrees\<name>`); never-examined worktrees sort first. Without this a
stable `git worktree list` order let the same long-lived unmerged head consume every
budget and starve the tail. The gate takes one process snapshot per sweep (re-taken
after 30 s) instead of two CIM scans per worktree. The receipt's `worktreeSweep`
carries `examined` (gate calls), `elapsedMs` and `stampWriteFailed`; `considered`
minus `examined` minus `young` is what the budget left unvisited.

## Lane bulk scratch (LANE-RECEIPT-SCRATCH-CLEANUP-1)

Without `-ScratchRoot`, TEMP/TMP default to `<WorkDir>\.claude-state\ls\<8-hex run hash>` (git-ignored; a path the hook's NA-7 admits; short on purpose, because a longer TEMP breaks git in pytest `tmp_path` repos at MAX_PATH). The child also gets `GIT_CEILING_DIRECTORIES` with the scratch root appended, so git repo discovery from a TEMP dir stops there instead of finding the worktree.
The per-run `-ScratchRoot` dir (TEMP/TMP) is removed at lane exit, but asm, shadow-build and probe dirs a
lane names by hand under `C:\mlvtmp` were never removed by anything (the retention timer files them as
`kind=other` / keep; 7 GiB across 73 dirs on 2026-10-12). A lane now lists each one, absolute path per
line, in `<RunDir>\scratch-paths.txt`. At exit, before the receipt is written,
`tools/coordination/Remove-LaneBulkScratch.ps1` copies each path's small text files (`*.txt`, `*.json`,
`*.log` under 1 MiB, at most 200 files / 20 MiB) to `<RunDir>\scratch-receipts\<n>-<leaf>\` and removes the
path. It refuses, and records why in the receipt's `bulkScratch.entries`, any path that is not plain
absolute and strictly inside `-BulkScratchRoot` (default `C:\mlvtmp`), is, contains or lies inside
`-ScratchRoot` or `-WorkDir` (a sibling is not refused), is or contains a git worktree, is or contains a
reparse point (never followed), is held by a live process (`kept` / `live-process`: the path or one under it
is a cwd, is on a command line, or is named by a script that process runs; a live process that names the
run's own dir holds everything the run registered, `kept` / `run-dir-active`; a live process whose cwd
cannot be read and is not exempted by the worktree-retirement rule, or with a script it can load that exists
and cannot be read, is `kept` / `holder-cwd-unknown` (the refusal names the pid even when the holder row
omits its file, file error or creation time); a probe
that cannot answer is `holder-probe-failed`, and it is not retried: every remaining entry gets the same
refusal), or whose lane branch has an open PR (or whose PR state cannot be read, including a failed branch
lookup; `gh` gets 60 s and is killed past it). The PR state is asked before the process snapshot is taken, so
a holder that starts during the probe is seen. A failure in the size or reparse walk is `walk-failed`, not `remove-failed`. It
never throws and never changes the lane's exit code or receipt state; `-KeepBulkScratch` records `kept` /
`opt-out` and removes nothing. More than 200 distinct manifest lines: the receipt's `bulkScratch.truncated`
is the count dropped. A lane without a manifest gets `bulkScratch: null`.

**Registering a path.** Call `tools/coordination/Register-LaneBulkScratch.ps1 -RunDir <dir> -Path <abs>`: it
appends one absolute path to `<RunDir>\scratch-paths.txt`, dedupes, and refuses (exit 2, one line
`REFUSED reason=...`) a relative path, a path outside `C:\mlvtmp` and a run dir that does not exist.
`Invoke-Lane.ps1` exports `MLV_LANE_RUN_DIR` and `MLV_LANE_SCRATCH_MANIFEST` to the agent process, so a lane
passes `-RunDir $env:MLV_LANE_RUN_DIR` with no hand-built path; a detached WMI chain script does not inherit
environment variables, so its launcher puts the run dir on the chain's command line and the chain passes
`-RunDir` explicitly. Guard: `tests/coordination/test_lane_bulk_scratch.py`.

## Detached children (LANE-DETACHED-CHILD-SURVIVES-LANE-EXIT-1)

A process a Claude lane starts with `Start-Process` (or any direct child) stays inside the kill-on-close job, so
it dies when the lane ends; measured 2026-10-21 through a real lane, 63 s after the lane process exited, the
`Start-Process` sleeper was dead and a `Win32_Process.Create` sleeper was alive. The sanctioned route for work
that must outlive a lane (a venue run, a watcher) is one `Win32_Process.Create` with `ShowWindow` 0, per child,
from its own `pwsh` process, which is what the board's `hub-tools\Start-HiddenDetached.ps1` does: WMI parents the
child to `WmiPrvSE`, outside the job. A lane must still finish its own turn in the foreground; a detached child
has no one to wake it. Its logs go to a fresh path, because a relaunch that reuses a finished job's id is refused
by the job queue (`UMRUN_JOBID_IN_USE`). Guard: `tests/coordination/test_lane_detached_child.py`.
