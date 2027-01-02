import glob
import hashlib
import os
import re
import json
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from fractions import Fraction
from pathlib import Path

import pytest


ROOT = Path(__file__).resolve().parents[2]
VALIDATOR = ROOT / "tools" / "coordination" / "validate_and_append_handoff.py"
WATCHDOG = ROOT / "tools" / "coordination" / "coordination_watchdog.py"
HEARTBEAT = ROOT / "tools" / "coordination" / "coordination-heartbeat.ps1"


def run(*args, cwd):
    return subprocess.run([sys.executable, *map(str, args)], cwd=cwd, text=True, capture_output=True)


def git(cwd, *args):
    return subprocess.run(["git", *args], cwd=cwd, text=True, capture_output=True, check=True).stdout.strip()


def init_repo(tmp_path):
    r"""`git init` a throwaway repo that survives a long TMPDIR.

    MEASURED 2026-09-05. With TMPDIR under a deep path, eleven tests in this file failed with
    `git add` reporting `Filename too long`. pytest's tmp_path adds
    `pytest-of-<user>/pytest-N/<testname>0/` on top of TMPDIR -- 220 chars here -- and Windows
    MAX_PATH bites at 260. The suite passed from `C:\mlvtmp\pt` and failed from the agent
    scratchpad, on the same commit and interpreter, so the result depended on WHERE it ran.
    A test that passes or fails by its temp directory is not testing what it claims to.

    THE ORDER MATTERS AND WAS FALSIFIED, because the obvious fix does not work:
      `git init` then `git config core.longpaths true`  -> init ITSELF dies, stat'ing
          .git/hooks/fsmonitor-watchman.sample, before any config can be set.
      `git -c core.longpaths=true init` alone           -> init succeeds, but -c is transient,
          so the very next bare `git add` fails exactly as before.
    Only -c ON THE INIT, followed by persisting it into the new repo, makes every later bare
    git call in these helpers safe.

    The repo already reaches for this mitigation elsewhere -- brokered_closeout.py's
    run_git_longpaths() and Invoke-WorkstreamLoop.ps1's worktree add both pass
    `-c core.longpaths=true`. These helpers were simply never given it.

    CI never sees this: hosted runners put RUNNER_TEMP at a short path like D:\_temp, which
    is why the trap survived to bite local runs only.
    """
    subprocess.run(
        ["git", "-c", "core.longpaths=true", "init", "-q"], cwd=tmp_path, check=True
    )
    subprocess.run(
        ["git", "config", "core.longpaths", "true"], cwd=tmp_path, check=True
    )


# COST (CI-SHARD8-GUARDRAILS-COST-1): the git repositories the fixtures below build cost six to forty-five git
# processes each and were rebuilt for every test that uses one (editing_board alone is called by 27 tests,
# coverage_repo by 17). Each distinct repository is now built ONCE per pytest session by the original builder
# (the `_build_*` functions, bodies unchanged) in a directory of its own, and every test copies that directory
# tree into its own tmp_path, so no test can see another's writes. Only repositories whose `.git` holds no
# absolute path are templated this way (no remote); stale_ref_repo, whose clone remembers its origin's path, is not.
_FIXTURE_TEMPLATES = {}
_TEMPLATE_BASE = {}


@pytest.fixture(scope="session", autouse=True)
def _fixture_template_base(tmp_path_factory):
    _TEMPLATE_BASE["dir"] = tmp_path_factory.getbasetemp()


def fixture_template(key, build):
    """Run `build(root)` once per `key` in a fresh directory of the session's base temp dir; return (root, its result)."""
    if key not in _FIXTURE_TEMPLATES:
        root = Path(tempfile.mkdtemp(prefix="guardrails-fixture-template-", dir=_TEMPLATE_BASE["dir"]))
        _FIXTURE_TEMPLATES[key] = (root, build(root))
    return _FIXTURE_TEMPLATES[key]


def make_repo(tmp_path):
    root, shas = fixture_template(("make_repo",), _build_make_repo)
    shutil.copytree(root, tmp_path, dirs_exist_ok=True)
    return shas


def _build_make_repo(tmp_path):
    init_repo(tmp_path)
    subprocess.run(["git", "config", "user.email", "test@example.com"], cwd=tmp_path, check=True)
    subprocess.run(["git", "config", "user.name", "Test"], cwd=tmp_path, check=True)
    (tmp_path / "seed.txt").write_text("seed\n")
    subprocess.run(["git", "add", "seed.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "seed"], cwd=tmp_path, check=True)
    start = git(tmp_path, "rev-parse", "HEAD")
    (tmp_path / "seed.txt").write_text("feature\n")
    subprocess.run(["git", "commit", "-qam", "feature"], cwd=tmp_path, check=True)
    feature = git(tmp_path, "rev-parse", "HEAD")
    return start, feature


def args(repo, start, feature, *extra):
    coord = repo / ".claude-state" / "coordination"
    coord.mkdir(parents=True)
    ledgers = [coord / "gpu.md", coord / "claude.md", coord / "codex.md"]
    for ledger in ledgers:
        ledger.write_text("# ledger\n")
    return [
        "--repo-root", repo, "--start", start, "--feature", feature,
        "--work-block", "wb-test", "--summary", "test handoff",
        "--changes", "coordination only", "--validation", "focused test pass",
        "--proof-boundary", "no product claim", "--request", "review exact range",
        "--ledger", ledgers[0], "--ledger", ledgers[1], "--codex-ledger", ledgers[2], *extra,
    ], ledgers


def test_validator_rejects_phantom_feature(tmp_path):
    start, feature = make_repo(tmp_path)
    command, _ = args(tmp_path, start, "e7311126f0f638f01eb06808f99a5e62908fc7b8")
    result = run(VALIDATOR, *command, cwd=tmp_path)
    assert result.returncode == 2
    assert "HANDOFF_BLOCKED" in result.stderr


def test_validator_mirrors_exact_payload(tmp_path):
    start, feature = make_repo(tmp_path)
    command, ledgers = args(tmp_path, start, feature)
    result = run(VALIDATOR, *command, cwd=tmp_path)
    assert result.returncode == 0, result.stderr
    range_token = f"{start}..{feature}"
    for ledger in ledgers:
        text = ledger.read_text()
        assert text.endswith("Reviewer: Claude\n")
        assert range_token in text
        assert "WorkBlock: wb-test" in text


def test_watchdog_escalates_after_two_missed_reviews(tmp_path):
    start, feature = make_repo(tmp_path)
    command, ledgers = args(tmp_path, start, feature)
    assert run(VALIDATOR, *command, cwd=tmp_path).returncode == 0
    state_file = tmp_path / ".claude-state" / "coordination" / "state.json"
    watch = ["--repo-root", tmp_path, "--state-file", state_file, "--missed-heartbeats", "2", "--ledger", ledgers[0], "--ledger", ledgers[1], "--ledger", ledgers[2]]
    result = run(WATCHDOG, *watch, cwd=tmp_path)
    assert result.returncode == 3
    assert json.loads(result.stdout)["state"] == "STALL"


def test_watchdog_repairs_missing_mirror_but_requires_ack(tmp_path):
    start, feature = make_repo(tmp_path)
    command, ledgers = args(tmp_path, start, feature)
    assert run(VALIDATOR, *command, cwd=tmp_path).returncode == 0
    codex_ledger = ledgers[2]
    codex_ledger.write_text("# ledger\n")
    state_file = tmp_path / ".claude-state" / "coordination" / "state.json"
    watch = ["--repo-root", tmp_path, "--state-file", state_file, "--repair-mirrors", "--ledger", ledgers[0], "--ledger", ledgers[1], "--ledger", ledgers[2]]
    result = run(WATCHDOG, *watch, cwd=tmp_path)
    assert result.returncode == 2
    payload = json.loads(result.stdout)
    assert payload["state"] == "ACK_REQUIRED"
    assert payload["repairedMirrors"] == [str(codex_ledger)]


def test_heartbeat_resolves_watchdog_beside_wrapper_not_under_repo_root(tmp_path):
    coord = tmp_path / ".claude-state" / "coordination"
    dual = coord / "dual-lane"
    dual.mkdir(parents=True)
    (coord / "gpu-lane-impl-review-sync.md").write_text("# gate\n")
    (dual / "claude.md").write_text("# claude\n")
    (dual / "codex.md").write_text("# codex\n")
    result = subprocess.run(
        [
            "pwsh.exe", "-NoLogo", "-NoProfile", "-NonInteractive",
            "-ExecutionPolicy", "Bypass", "-File", str(HEARTBEAT),
            "-RepoRoot", str(tmp_path), "-Once",
        ],
        text=True,
        capture_output=True,
    )
    assert result.returncode == 0, result.stderr
    assert json.loads(result.stdout)["state"] == "IDLE"
    assert not (tmp_path / "tools" / "coordination" / "coordination_watchdog.py").exists()


def test_supplied_timestamp_must_be_a_real_instant(tmp_path):
    """STAMP-APPENDER-1: --timestamp was written into the entry verbatim, so NOT-A-CLOCK
    reached the ledger heading. The closeout gate BLOCKS on a heading it cannot parse
    (content_approval_unparsable_heading), so this appender could stop finalize by itself.
    A real instant must still pass through UNCHANGED: --timestamp exists for replay and
    fixtures, and silently rewriting it would surprise those callers."""
    start, feature = make_repo(tmp_path)

    # subject: a non-instant is refused before anything is appended
    command, ledgers = args(tmp_path, start, feature)
    result = run(VALIDATOR, *command, "--timestamp", "NOT-A-CLOCK", cwd=tmp_path)
    assert result.returncode != 0, result.stdout
    assert "ISO-8601" in (result.stderr + result.stdout)
    for ledger in ledgers:
        assert "NOT-A-CLOCK" not in ledger.read_text()

    # control: a real instant is accepted AND preserved byte-for-byte
    second = tmp_path / "second"
    second.mkdir()
    start2, feature2 = make_repo(second)
    command2, ledgers2 = args(second, start2, feature2)
    exact = "2000-01-02T03:04:05+00:00"
    ok = run(VALIDATOR, *command2, "--timestamp", exact, cwd=second)
    assert ok.returncode == 0, ok.stderr
    assert any(exact in ledger.read_text() for ledger in ledgers2)


LOOP = ROOT / "tools" / "coordination" / "Invoke-WorkstreamLoop.ps1"
WORKSTREAM = ROOT / "tools" / "coordination" / "Invoke-Workstream.ps1"
# The landing probe was extracted out of Invoke-Workstream.ps1 so queue-derive.ps1 could consult
# the SAME rules instead of growing a second copy that would be widened once and left stale. The
# three probe tests below follow it: their subject never changed, only which file owns it.
PROBE = ROOT / "tools" / "coordination" / "landing-probe.ps1"
DERIVE = ROOT / "tools" / "coordination" / "queue-derive.ps1"


def test_cycle_receipt_stamp_has_exactly_one_assignment():
    """The cycle-receipt filename is built from $stamp, which must stay a formatted STRING.

    On 2026-09-04 the daily-budget fix (PR #37) reused `$stamp` as a per-row [datetime]
    inside the counting loop -- same script scope, between the assignment and the use. The
    receipt path then interpolated with the current culture as
    'cycle-09\04\2026 09:05:02.json': "/" became directory separators and ":" is illegal
    in a Windows filename, so WriteAllText threw and the scheduled task exited 1 for ~4.5 h
    while writing no audit record.

    Asserted on the source rather than by running the loop: the loop syncs a git worktree,
    reads the live dispatch log and writes into .claude-state, so executing it under test
    would mutate real board state. The repo already asserts source shape this way in
    tools/repo_hygiene/test_repo_hygiene.py.
    """
    text = LOOP.read_text(encoding="utf-8")

    # the receipt is still built from $stamp
    assert 'cycle-$stamp.json' in text

    # ...and $stamp is assigned exactly once, at script scope
    assignments = re.findall(r"^\s*\$stamp\s*=", text, re.MULTILINE)
    assert len(assignments) == 1, (
        "$stamp must have exactly one assignment; a second one clobbers the receipt "
        "filename. Found %d." % len(assignments)
    )

    # ...and that one assignment produces a filename-safe format, not a culture default
    assert re.search(r"\$stamp\s*=\s*\$cycleStart\.ToString\('yyyyMMddTHHmmssZ'\)", text), (
        "$stamp must be formatted with an explicit invariant pattern; a culture-default "
        "ToString() yields '/' and ':' which are illegal in a Windows path."
    )


def test_a_transient_fetch_failure_does_not_halt_the_cycle():
    """One blip must not cost a whole 45-minute cycle.

    Observed 2026-09-04T18:01:22Z: the loop wrote
    haltedReason="git fetch fork failed (exit 128); driver worktree may be stale" and
    dispatched nothing. The cause was lock contention with a concurrent git operation on the
    same repository -- the identical fetch succeeded by hand moments later, and the driver
    worktree was neither stale nor broken. The old code halted on the FIRST non-zero exit, so
    a blip and a genuinely broken remote were indistinguishable.

    Asserted on the source for the reason documented in
    test_cycle_receipt_stamp_has_exactly_one_assignment: running the loop syncs a real git
    worktree and writes into .claude-state, so it would mutate live board state.
    """
    text = LOOP.read_text(encoding="utf-8")
    lines = text.splitlines()

    assert "function Invoke-GitFetchFork" in text, "no bounded retry helper"

    # the helper must attempt more than once
    attempts_line = [ln for ln in lines if "$Attempts" in ln and "param(" in ln]
    assert attempts_line, "Invoke-GitFetchFork must take a bounded $Attempts parameter"
    digits = "".join(ch for ch in attempts_line[0].split("$Attempts", 1)[1] if ch.isdigit())
    assert digits and int(digits[0]) > 1, "a single attempt is not a retry"

    # THE ANTI-PATTERN: a bare fetch whose very next line halts the cycle
    stale = "driver worktree may be stale"
    for i, ln in enumerate(lines):
        is_bare_fetch = ("git -C $RepoRoot fetch fork" in ln) and ("Invoke-GitFetchFork" not in ln)
        if not is_bare_fetch:
            continue
        following = lines[i + 1] if i + 1 < len(lines) else ""
        assert stale not in following, (
            "line %d halts the cycle on a single fetch attempt: %s" % (i + 1, ln.strip())
        )

    # the halt message reports the attempt count, so receipts stay diagnosable
    assert "attempts; " + stale in text


def test_landing_probe_knows_the_verbs_and_connectors_that_actually_get_used():
    """Two MEASURED misses on 2026-09-05, both from real merged PR bodies.

    PR #53: "Closes OWN-2 and delivers GATE-RESIDUALS-1(b)" -- OWN-2 was skipped,
    GATE-RESIDUALS-1 was not, and the loop spent a lane on it at 02:11Z.
    PR #52: "Closes queue item OWN-1-PRECEDENCE" -- only "card" was permitted between the verb
    and the id, so that missed too, and the near-miss diagnostic surfaced it on its first run.

    The vocabulary is a fixed list, and every writer who does not know it costs a dispatch.
    """
    text = PROBE.read_text(encoding="utf-8")
    assert "delivers" in text, "landing verb 'delivers' not accepted"
    assert "queue" in text, "'queue item' connector not accepted"


def test_a_bare_id_in_prose_still_does_NOT_count_as_landing():
    """The load-bearing asymmetry, from the probe's own comment: a false positive SKIPS
    genuinely open work, which is strictly worse than re-dispatching finished work. Widening
    the vocabulary must never reach a bare mention."""
    text = PROBE.read_text(encoding="utf-8")
    line = [l for l in text.splitlines() if "$script:LandingVerbs" in l and "=" in l]
    assert line, "landing verb list not found"
    assert "lands|closes|fixes|resolves|delivers" in line[0], (
        "the match is no longer gated behind an explicit landing verb"
    )


def test_near_misses_are_summarised_not_printed_per_card():
    """The first draft printed one line per near-miss and produced TEN on a single run, mostly
    genuine prose mentions. A diagnostic that fires every run is one nobody reads -- which is
    exactly the failure it exists to prevent."""
    text = WORKSTREAM.read_text(encoding="utf-8")
    assert "$nearMisses" in text, "near-miss diagnostic absent"
    assert "NEAR-MISS ($($nearMisses.Count))" in text, "near-misses are not summarised into one line"
    assert "NOT skipped" in text, "the diagnostic must say it did not act on the near-miss"


# --- pre-dispatch hosted GitHub evidence ----------------------------------------------------
# MEASURED 2026-09-05: FACTORY-MATURITY-1-CLAUDE and FACTORY-MATURITY-1-OPUS, both priority 1,
# consumed two lane slots each and both returned the same wall -- `gh` answers "Access is denied"
# inside the read-only lane sandbox. The same gh, token and machine work from an interactive
# session; gh resolves its token through the Windows credential keyring and the sandbox denies
# that read. PR #55 had already TOLD lanes this might happen and that saying so is a FINDING, and
# both lanes did say so, correctly -- and were dispatched into the wall anyway, because the brief
# only taught them to report the limitation and never removed it.
#
# Asserted on the source, for the reason given in
# test_cycle_receipt_stamp_has_exactly_one_assignment: running Invoke-Workstream reads the live
# queue and writes a prompt and a run directory into real .claude-state, so executing it under
# test would mutate board state. Behavioural verification is a subject/falsifier pair run by hand
# (real gh -> "gh-evidence 5/5 export(s) ok"; a stub gh on PATH that exits 1 with "Access is
# denied" -> "gh-evidence 0/4", the section headed "THE EXPORT FAILED", and dispatch continues).


def test_hosted_evidence_is_collected_by_the_dispatcher_not_left_to_the_lane():
    """A warning in a prompt is not a fix; it is a nicer way to fail. The dispatcher runs in the
    venue where gh works and was already calling it for the landing probe, so the evidence was
    always one command away from the process doing the dispatching."""
    text = WORKSTREAM.read_text(encoding="utf-8")
    assert "$needsHostedEvidence" in text, "no hosted-evidence classification"
    assert "github-evidence" in text, "no export directory beside the run"
    # the export must actually shell out to gh from here, not merely describe it
    assert "& gh @ghArgs" in text, "the dispatcher does not itself invoke gh for the export"
    # ...and the brief must forbid the lane from retrying it. Doubled backticks: inside the
    # here-string a backtick is PowerShell's escape character, so ``gh`` is what renders as `gh`.
    assert "DO NOT RETRY ``gh`` YOURSELF" in text, "the brief does not stop the lane re-hitting the wall"


def test_the_run_directory_is_named_before_the_brief_that_cites_it():
    """The brief has to name files this script is about to write. $runDir was originally computed
    at dispatch time, AFTER the brief and only on the non-dry-run path -- so a section naming the
    export directory could not exist, and -DryRun could not be used to inspect one.

    Exactly one assignment, for the same reason $stamp has exactly one: a second one further down
    would silently point the lane at a directory that never receives the export.
    """
    text = WORKSTREAM.read_text(encoding="utf-8")
    for var in ("$runDir", "$stamp"):
        assignments = re.findall(r"(?m)^\s*" + re.escape(var) + r"\s*=", text)
        assert len(assignments) == 1, (
            "%s must have exactly one assignment; found %d" % (var, len(assignments))
        )
    assert text.index("$runDir = Join-Path") < text.index("$brief = @\""), (
        "$runDir is assigned after the brief is built, so the brief cannot name the export"
    )


def test_the_export_fails_open_and_says_why_rather_than_only_that_it_failed():
    """Fail-open, exactly like the landing probe: an unreadable signal must never silently shrink
    the board. And the REASON is kept, not just the exit code -- 'Access is denied' and a 404 send
    a reader to completely different places, and collapsing both to 'gh failed' is how a venue
    problem gets misfiled as an authorization problem for a second time."""
    text = WORKSTREAM.read_text(encoding="utf-8")
    assert "CANNOT-DETERMINE: gh not on PATH" in text, "a missing gh must not be fatal"
    assert "$why" in text and "no stderr" in text, "the failure reason is not preserved"

    # nothing between the export block and the READ-ONLY dispatch's own -DryRun check may exit:
    # a failed export must still dispatch, with the lane told plainly that those facts are
    # UNVERIFIED. Scoped to AFTER "the brief" marker (rather than the first "if ($DryRun)" in the
    # file) because TOOL-LOOP-PLUMBING-1 added a second, earlier dispatch path (-AllowEdits) with
    # its own unrelated -DryRun check.
    start = text.index("$needsHostedEvidence =")
    brief = text.index("# ------------------------------------------------------------------ the brief")
    end = text.index("if ($DryRun)", brief)
    assert not re.search(r"(?m)^\s*exit\s+\d", text[start:end]), (
        "the hosted-evidence export can halt dispatch; it must fail open"
    )
    assert "UNVERIFIED" in text[start:end], "a failed export must tell the lane the facts are UNVERIFIED"


def test_dry_run_admits_the_export_already_happened():
    """-DryRun really does write the export -- that is the point, it is how you inspect what a
    lane would receive. Printing a bare 'nothing dispatched' would be a lie by omission about a
    directory this command just created. TOOL-LOOP-PLUMBING-1 added a second dry-run notice for
    the -AllowEdits path (about its own real-then-removed worktree) -- checking ANY line here,
    not just the first, keeps this test about the read-only path's own disclosure."""
    text = WORKSTREAM.read_text(encoding="utf-8")
    dry = [ln for ln in text.splitlines() if "DRY RUN" in ln and "Write-Output" in ln]
    assert dry, "no dry-run notice"
    assert any("on disk" in ln for ln in dry), "dry run does not disclose that the export is real"



def test_the_title_match_is_verb_gated_exactly_like_the_body_match():
    """MEASURED 2026-09-05. The title match used to be unconditional, on the theory that a card id
    in a merge subject implies a landing. PR #41 falsifies it: titled "(addresses
    STAMP-APPENDER-1)", body saying "this PR says addresses, not lands: a false landing signal
    would mark the card done and skip remaining work". The probe skipped the open card anyway.

    Gating costs nothing: across all 51 merged PRs and 117 queue ids there are exactly three title
    matches, and both real landings (#23, #38) read "lands".
    """
    text = PROBE.read_text(encoding="utf-8")
    body = text[text.index("function Get-CardLandingEvidence"):]
    # Only the LANDING decision is under test. The near-miss detector below it legitimately
    # matches a bare mention against the title -- that is its whole job, and it reports rather
    # than acting. The line that assigns $hit is the one that decides "landed".
    decisions = [l for l in body.splitlines() if "$hit = " in l and "-match" in l]
    assert len(decisions) == 2, "expected exactly a title and a body landing decision, got %d" % len(decisions)
    for line in decisions:
        assert "$rxLanding" in line and "$rxMention" not in line, (
            "a landing decision is made on something other than the verb-gated regex: %s" % line.strip()
        )
    assert any("$_.title" in l for l in decisions), "the title is no longer consulted at all"


def test_the_near_miss_matcher_has_a_word_boundary_on_BOTH_sides():
    """MEASURED 2026-09-05. The landing regex always had a leading `(?<![A-Za-z0-9-])`; the
    near-miss regex did not, and nobody noticed because it only ever over-reports. PR #42's body
    names the PROMPT FILE `ws-GATE-ID-3`, and the unanchored matcher found the card id inside that
    filename -- a near-miss for a card that PR never mentioned. Every generated prompt on this
    board is named `ws-<CARD-ID>-<stamp>.md`, so this misfires structurally, not by bad luck."""
    text = PROBE.read_text(encoding="utf-8")
    fn = text[text.index("function Get-MentionRegex"):text.index("function Get-CardLandingEvidence")]
    assert "(?<![A-Za-z0-9-])" in fn, "the mention regex can match inside a longer token (e.g. ws-<ID>)"
    assert "(?![A-Za-z0-9-])" in fn, "the mention regex can match a longer id (C2-SUBMIT-2 vs -22)"


def test_the_probe_is_shared_and_not_copied_into_its_callers():
    """Two tools ask 'did this card land'. A second copy of the vocabulary would be widened once
    and left stale -- this board's most frequently paid failure. Both must DOT-SOURCE the probe,
    and neither may carry its own matcher."""
    for caller in (WORKSTREAM, DERIVE):
        text = caller.read_text(encoding="utf-8")
        assert "landing-probe.ps1" in text, "%s does not consult the shared probe" % caller.name
        assert "Get-CardLandingEvidence" in text, "%s does not call the shared probe" % caller.name
        assert "gh pr list" not in text, (
            "%s re-implements the probe instead of consulting it" % caller.name
        )


def test_the_shared_probe_sets_no_strictmode_on_its_callers():
    """It is DOT-SOURCED, so anything it sets lands in the CALLER's scope. An earlier draft set
    `-Version Latest` and immediately broke queue-derive.ps1, which reads optional queue fields
    that are legitimately absent -- a shared helper silently changing an unrelated script's
    semantics just by being consulted."""
    text = PROBE.read_text(encoding="utf-8")
    active = [l for l in text.splitlines() if "Set-StrictMode" in l and not l.strip().startswith("#")]
    assert not active, "the dot-sourced probe imposes strictness on its callers: %s" % active


def test_queue_derive_fails_open_when_the_landing_probe_cannot_run():
    """An unreadable signal must never silently shrink the board. The probe's status is printed on
    EVERY run, including when it could not run: a check whose failure looks identical to a pass is
    the defect queue-derive.ps1 exists to refuse."""
    text = DERIVE.read_text(encoding="utf-8")
    assert "queue-derive: landing-probe {0}" in text, "probe status is not reported unconditionally"
    assert "NoLandingProbe" in text, "no way to run the ancestry axis without the network"
    probe = PROBE.read_text(encoding="utf-8")
    assert probe.count("cannot-determine:") >= 3, "the probe does not fail open on every failure path"


def test_an_open_card_naming_no_sha_is_reported_not_silently_passed():
    """THE BLIND SPOT THIS EXISTS TO CLOSE. On 2026-09-05 six landed cards named no sha and the
    tool printed NO MISMATCHES. An item the sha axis cannot judge must be VISIBLE, and if a merged
    PR claims it behind a landing verb it must be a MISMATCH -- not folded into either."""
    text = DERIVE.read_text(encoding="utf-8")
    assert "NO-SHA-EVIDENCE" in text, "items the sha axis cannot judge are not tracked"
    assert "STALE-LANDED-IN-PR" in text, "the PR axis produces no finding"
    assert "NOT a mismatch, nothing to check them against" in text, (
        "an unjudgeable item must not be reported as a disagreement"
    )

# --- assert-script-currency.ps1 -------------------------------------------------------------
# The board root is the only checkout carrying .claude-state/, and it routinely sits on a peer
# branch. Running a tool from there by absolute path silently executes a stale copy: the script
# exits 0 and prints a wrong answer. These tests pin the guard that refuses that, and pin the
# fail-OPEN direction -- a guard that blocked on "I could not check" would be worse than the bug.

GUARD = ROOT / "tools" / "coordination" / "assert-script-currency.ps1"
GUARDED = [
    ROOT / "tools" / "coordination" / "queue-derive.ps1",
    ROOT / "tools" / "coordination" / "board-health-sweep.ps1",
]


def guard_status(script_path, ref="fork/master", env=None):
    """Run the guard with -PassThru and return its status, or 'THREW' when it refuses."""
    cmd = (
        "try { (& '%s' -ScriptPath '%s' -Ref '%s' -PassThru).status } "
        "catch { 'THREW' }" % (GUARD.as_posix(), Path(script_path).as_posix(), ref)
    )
    import os
    e = dict(os.environ)
    e.pop("MLV_ALLOW_STALE_TOOLS", None)
    if env:
        e.update(env)
    out = subprocess.run(
        ["pwsh", "-NoProfile", "-Command", cmd], text=True, capture_output=True, env=e
    ).stdout.strip().splitlines()
    return out[-1].strip() if out else ""


def currency_repo(tmp_path):
    root, _ = fixture_template(("currency_repo",), _build_currency_repo)
    shutil.copytree(root, tmp_path, dirs_exist_ok=True)
    return tmp_path / "tool.ps1"


def _build_currency_repo(tmp_path):
    """A repo with a 'fork/master' ref and a tracked script, so the guard has something to compare."""
    init_repo(tmp_path)
    subprocess.run(["git", "config", "user.email", "t@e.com"], cwd=tmp_path, check=True)
    subprocess.run(["git", "config", "user.name", "T"], cwd=tmp_path, check=True)
    script = tmp_path / "tool.ps1"
    script.write_text("Write-Output 'original'\n")
    subprocess.run(["git", "add", "tool.ps1"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "seed"], cwd=tmp_path, check=True)
    # A local ref literally named refs/remotes/fork/master, so no network or remote is needed.
    subprocess.run(
        ["git", "update-ref", "refs/remotes/fork/master", git(tmp_path, "rev-parse", "HEAD")],
        cwd=tmp_path, check=True,
    )
    return script


def test_currency_guard_passes_when_the_file_matches_the_reference(tmp_path):
    script = currency_repo(tmp_path)
    assert guard_status(script) == "current"


def test_currency_guard_refuses_when_the_file_differs_from_the_reference(tmp_path):
    script = currency_repo(tmp_path)
    script.write_text("Write-Output 'a stale peer-branch copy'\n")
    assert guard_status(script) == "THREW"


def test_currency_guard_refusal_names_the_branch_the_checkout_is_on(tmp_path):
    # The message has to say WHY, or the reader treats it as noise and sets the hatch reflexively.
    script = currency_repo(tmp_path)
    subprocess.run(["git", "checkout", "-qb", "diag/some-peer-branch"], cwd=tmp_path, check=True)
    script.write_text("Write-Output 'drifted'\n")
    cmd = "try { & '%s' -ScriptPath '%s' } catch { $_.Exception.Message }" % (
        GUARD.as_posix(), script.as_posix(),
    )
    import os
    e = dict(os.environ)
    e.pop("MLV_ALLOW_STALE_TOOLS", None)  # an inherited hatch would make this pass vacuously
    out = subprocess.run(
        ["pwsh", "-NoProfile", "-Command", cmd], text=True, capture_output=True, env=e
    )
    blob = out.stdout + out.stderr
    assert "diag/some-peer-branch" in blob
    assert "MLV_ALLOW_STALE_TOOLS" in blob


def test_currency_guard_honours_the_escape_hatch(tmp_path):
    script = currency_repo(tmp_path)
    script.write_text("Write-Output 'deliberately modified'\n")
    assert guard_status(script, env={"MLV_ALLOW_STALE_TOOLS": "1"}) == "skipped"


def test_currency_guard_allows_a_file_not_yet_present_on_the_reference(tmp_path):
    # A brand-new script is not stale. Blocking here would make it impossible to add one.
    script = currency_repo(tmp_path)
    fresh = script.parent / "brand-new.ps1"
    fresh.write_text("Write-Output 'new'\n")
    assert guard_status(fresh) == "untracked-on-ref"


def test_currency_guard_fails_open_when_the_reference_does_not_resolve(tmp_path):
    # A lane sandbox or a fresh clone has no 'fork' remote. That is missing infrastructure,
    # not proven drift, so the guard must stay silent rather than halt the caller.
    script = currency_repo(tmp_path)
    script.write_text("Write-Output 'differs'\n")
    assert guard_status(script, ref="nonexistent/ref") == "unknown"


def test_currency_guard_fails_open_outside_a_git_working_tree(tmp_path):
    loose = tmp_path / "loose.ps1"
    loose.write_text("Write-Output 'x'\n")
    assert guard_status(loose) == "unknown"


def test_the_read_only_board_diagnostics_actually_invoke_the_guard(tmp_path):
    # Without this, the guard could quietly stop being wired and nothing would notice.
    for script in GUARDED:
        body = script.read_text(encoding="utf-8")
        assert "assert-script-currency.ps1" in body, f"{script.name} no longer invokes the guard"
        assert "-ScriptPath $PSCommandPath" in body, f"{script.name} guards the wrong path"

# --- Invoke-Workstream: a malformed priority must not stop dispatch -------------------------
# Get-Rank used a bare [int] cast. On a non-numeric string that THROWS, and the throw lands
# inside Sort-Object -Property { Get-Rank $_ }, killing selection -- while the script still
# exits 0, so the loop records a normal cycle that dispatched nothing. Silent starvation is
# worse than a halt because nothing reports it. queue.json demonstrably carries prose in this
# field (DISPATCH-CDX-14, DISPATCH-CDX-15), so the authoring habit is real, not hypothetical.



def workstream_dry_run(tmp_path, items, track="factory"):
    queue = tmp_path / "queue.json"
    queue.write_text(json.dumps({"schema": "test", "items": items}), encoding="ascii")
    return subprocess.run(
        [
            "pwsh", "-NoProfile", "-File", str(WORKSTREAM),
            "-Track", track, "-DryRun", "-NoLandingProbe", "-QueuePath", str(queue),
        ],
        text=True, capture_output=True,
    )


# 'queued', not 'booked': PR #63 made the dispatcher's admission an ALLOWLIST derived from
# queue.json's own note, where booked means "named trigger, not schedulable". These fixtures
# exist to reach Get-Rank, so they must carry a state a lane actually owns. The rule is right;
# the fixture was relying on booked being dispatchable, which it never should have been.
NUMERIC_CARD = {"id": "NUMERIC-1", "state": "queued", "track": "factory", "priority": 1, "title": "normal"}
PROSE_CARD = {
    "id": "PROSE-1", "state": "queued", "track": "factory",
    "priority": "CRITICAL PATH - the cap is now two blocks away, not one",
    "title": "prose in the priority field",
}


def test_a_prose_priority_does_not_stop_the_dispatcher_selecting(tmp_path):
    out = workstream_dry_run(tmp_path, [NUMERIC_CARD, PROSE_CARD])
    assert "card=NUMERIC-1" in out.stdout, out.stdout + out.stderr
    assert "Sort-Object" not in out.stderr, "selection still dies on the cast"


def test_a_prose_priority_is_reported_loudly_rather_than_swallowed(tmp_path):
    # Ranking it 999 silently would hide a card that someone deliberately marked urgent.
    out = workstream_dry_run(tmp_path, [NUMERIC_CARD, PROSE_CARD])
    assert "NON-NUMERIC PRIORITY" in out.stderr
    assert "PROSE-1" in out.stderr


def test_the_priority_warning_stays_off_machine_readable_stdout(tmp_path):
    # The [WORKSTREAM] stdout lines are parsed, and emitting inside a Sort-Object property
    # block would make the sort key an array rather than an int.
    out = workstream_dry_run(tmp_path, [NUMERIC_CARD, PROSE_CARD])
    assert "NON-NUMERIC PRIORITY" not in out.stdout


def test_the_priority_warning_is_emitted_once_per_card(tmp_path):
    # Sort-Object may evaluate the property block more than once per item.
    out = workstream_dry_run(tmp_path, [NUMERIC_CARD, PROSE_CARD])
    assert out.stderr.count("NON-NUMERIC PRIORITY on card 'PROSE-1'") == 1


def test_a_card_with_a_prose_priority_is_still_dispatchable(tmp_path):
    # Ranked last, not excluded -- a malformed field must not make work unreachable.
    out = workstream_dry_run(tmp_path, [PROSE_CARD])
    assert "card=PROSE-1" in out.stdout, out.stdout + out.stderr


def test_a_wholly_numeric_queue_produces_no_priority_warning(tmp_path):
    out = workstream_dry_run(tmp_path, [NUMERIC_CARD])
    assert "NON-NUMERIC PRIORITY" not in out.stderr
    assert "card=NUMERIC-1" in out.stdout


# --- Invoke-Lane: the exit code must be the truth ------------------------------------------
# The script's own header says "it is alive because it is running and dead when it exits, and the
# exit code is the truth" -- and it did not honour that at its own boundary. It computed the
# lane's exit code, wrote it into the receipt, printed it, then fell off the end, which exits 0.
# Invoke-Workstream captured that 0 and logged laneExitCode=0, so a failed lane was recorded as a
# success. Measured 2026-09-05: two of twelve dispatches hit HTTP 429 ("You've hit your session
# limit"), produced nothing, carried exitCode 1 in their receipts and laneExitCode 0 in the log.

LANE_RUNNER = ROOT / "tools" / "coordination" / "Invoke-Lane.ps1"


def test_invoke_lane_propagates_its_exit_code_instead_of_falling_off_the_end():
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "exit $propagated" in body, (
        "Invoke-Lane must exit with the lane's outcome; falling off the end exits 0 and makes "
        "every failed lane look successful to Invoke-Workstream's laneExitCode"
    )


def test_invoke_lane_maps_the_negative_sentinels_rather_than_passing_them_through():
    # -1 would surface as 255 through a process exit code, and -999 does not survive at all.
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "-1      { 124 }" in body, "timeout sentinel is not mapped"
    assert "-999    { 127 }" in body, "never-completed sentinel is not mapped"


# --- LANE-CHILD-LOADER-DIALOG-ON-OWNER-DESKTOP-1: a lane child must never raise a modal dialog ----------
# MEASURED 2026-11-04 ~21:09Z: lj92-find-old.exe (libwinpthread-1.dll, then libgomp-1.dll not found) put Windows System Error boxes on the owner's
# desktop. A child inherits its parent's error mode, so Invoke-Lane sets SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX
# before it starts anything. Covered here: a grandchild through cmd.exe and one through ProcessStartInfo (the way Invoke-Lane starts its lane child).
# NOT covered: a child that resets its own mode, and a process started through WMI (its parent is WmiPrvSE, so it inherits nothing from the lane).
LANE_ERROR_MODE_FLAGS = 0x8003
_LANE_ERROR_MODE_PWSH = shutil.which("pwsh")
lane_error_mode_only = pytest.mark.skipif(
    sys.platform != "win32" or _LANE_ERROR_MODE_PWSH is None,
    reason="the Windows error mode (SetErrorMode / GetErrorMode) exists only on the Windows venue",
)


def _lane_error_mode_block(runner):
    body = runner.read_text(encoding="utf-8").replace("\r\n", "\n")
    begin, end = "# LANE-CHILD-ERROR-MODE-BEGIN\n", "# LANE-CHILD-ERROR-MODE-END"
    assert begin in body and end in body, "Invoke-Lane lacks the LANE-CHILD-ERROR-MODE block"
    return body[body.index(begin) + len(begin):body.index(end)]


def _lane_error_mode_chain(tmp_path, runner, env=None):
    """Parent resets its mode to 0, runs Invoke-Lane's own block, then reads the mode in two grandchildren."""
    probe = tmp_path / "get-mode.ps1"
    probe.write_text(
        "Add-Type -TypeDefinition 'using System; using System.Runtime.InteropServices; "
        "public static class ProbeErrMode { [DllImport(\"kernel32.dll\")] public static extern uint GetErrorMode(); }'\n"
        "'mode={0}' -f [ProbeErrMode]::GetErrorMode()\n",
        encoding="ascii",
    )
    parent = tmp_path / "parent.ps1"
    parent.write_text(
        "$ErrorActionPreference = 'Stop'\n"
        "Add-Type -TypeDefinition 'using System; using System.Runtime.InteropServices; "
        "public static class TestErrModeReset { [DllImport(\"kernel32.dll\")] public static extern uint SetErrorMode(uint m); }'\n"
        "[void][TestErrModeReset]::SetErrorMode(0)   # a clean parent: the test must not pass on a mode it inherited\n"
        + _lane_error_mode_block(runner)
        + f"$pwsh = '{_LANE_ERROR_MODE_PWSH}'\n"
        f"$probe = '{probe}'\n"
        "$viaCmd = (& cmd.exe /c \"`\"$pwsh`\" -NoProfile -NonInteractive -File `\"$probe`\"\") -join ' '\n"
        "$psi = [System.Diagnostics.ProcessStartInfo]::new()\n"
        "$psi.FileName = $pwsh; $psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true\n"
        "foreach ($a in '-NoProfile','-NonInteractive','-File',$probe) { $psi.ArgumentList.Add($a) }\n"
        "$p = [System.Diagnostics.Process]::Start($psi); $viaPsi = $p.StandardOutput.ReadToEnd(); $p.WaitForExit()\n"
        "'cmd: ' + $viaCmd\n"
        "'psi: ' + $viaPsi.Trim()\n",
        encoding="ascii",
    )
    done = subprocess.run(
        [_LANE_ERROR_MODE_PWSH, "-NoProfile", "-NonInteractive", "-File", str(parent)],
        text=True, capture_output=True, timeout=120, env=env,
    )
    modes = {m.group(1): int(m.group(2)) for m in re.finditer(r"^(cmd|psi): mode=(\d+)", done.stdout, re.M)}
    return done, modes


@lane_error_mode_only
def test_invoke_lane_error_mode_reaches_a_grandchild(tmp_path):
    done, modes = _lane_error_mode_chain(tmp_path, LANE_RUNNER)
    assert set(modes) == {"cmd", "psi"}, f"the probe chain did not report both grandchildren: {done.stdout!r} {done.stderr!r}"
    for path, mode in modes.items():
        assert mode & LANE_ERROR_MODE_FLAGS == LANE_ERROR_MODE_FLAGS, (
            f"grandchild via {path} has error mode 0x{mode:04X}; SEM_FAILCRITICALERRORS (0x0001) is what keeps a missing-DLL "
            "dialog off the desktop, and the grandchild must carry 0x8003"
        )


@lane_error_mode_only
def test_invoke_lane_error_mode_is_set_when_the_environment_has_no_os_variable(tmp_path):
    # Adversary A1 on 74a5d6e7: a Windows process started with OS unset skipped the whole block, warning included, so its children kept the default mode.
    env = {name: value for name, value in os.environ.items() if name.upper() != "OS"}
    done, modes = _lane_error_mode_chain(tmp_path, LANE_RUNNER, env=env)
    assert set(modes) == {"cmd", "psi"}, f"the probe chain did not report both grandchildren: {done.stdout!r} {done.stderr!r}"
    for path, mode in modes.items():
        assert mode & LANE_ERROR_MODE_FLAGS == LANE_ERROR_MODE_FLAGS, f"with OS unset, the grandchild via {path} has error mode 0x{mode:04X}"


# The ordering pin: HUB-VM gate, then the error-mode block, then the first launch. r1 searched the text for three spellings, so a native `&` or a helper
# call ahead of the block passed. This reads PowerShell's own AST, so comments, strings and function DEFINITIONS are not launches, by construction.
#
# How a new helper gets covered: nothing to register. Ahead of the block ONLY the commands in LANE_PRE_BLOCK_COMMANDS may run, so a call to any other
# name (a new helper, a bare native such as `git status`, Start-Process, Invoke-CimMethod, Add-Type) fails, including a helper that starts nothing.
# A new command that is truly in-process joins the list in review, or goes below the block. The lint is dot-sourced and called ahead of the block, so
# its whole text is held to the same rule (LANE_LINT_COMMANDS, plus the functions it defines), and its top level may only define functions and assign.
# GAP, stated plainly: this reads syntax, not runtime. A launch through reflection, $ExecutionContext.InvokeCommand, a method of an unlisted .NET type
# other than `.Start(...)`, or a function that shadows a listed command is not seen.
LANE_PRE_BLOCK_COMMANDS = (
    "Set-StrictMode", "Test-Path", "Get-Content", "Resolve-Path", "Join-Path", "Select-Object",
    "Test-HubHost", "Get-LocalPlaybackPromptFindings",
)
LANE_LINT_COMMANDS = (
    "ConvertFrom-Json", "ForEach-Object", "Get-Content", "Join-Path", "New-Object", "Sort-Object", "Test-Path", "Where-Object",
)
# $env:OS alone is not enough: a process started with a scrubbed environment has no OS variable (adversary A1), so the platform check sits beside it.
LANE_ERROR_MODE_GUARD = "if ($env:OS -eq 'Windows_NT' -or [Environment]::OSVersion.Platform -eq 'Win32NT') {"
_LANE_LAUNCH_SCANNER = r"""
using namespace System.Management.Automation.Language
param([Parameter(Mandatory = $true)][string]$CaseRoot, [Parameter(Mandatory = $true)][string]$AllowFile, [Parameter(Mandatory = $true)][string]$LintAllowFile)
$ErrorActionPreference = 'Stop'
$allow = @(Get-Content -LiteralPath $AllowFile)
$lintAllow = @(Get-Content -LiteralPath $LintAllowFile)

function Test-InsideFunction($Node) {
    for ($p = $Node.Parent; $null -ne $p; $p = $p.Parent) { if ($p -is [FunctionDefinitionAst]) { return $true } }
    return $false
}
# A process-start primitive, whatever the allowlist says. $null when the node is none.
function Get-Primitive($Node) {
    if ($Node -is [CommandAst]) {
        if ($Node.InvocationOperator -eq [TokenKind]::Ampersand) { return 'call-operator' }
        if ($Node.Extent.Text -match 'Diagnostics\.Process') { return 'process-type-by-name' }
        return $null
    }
    if ($Node -is [InvokeMemberExpressionAst]) {
        if ($Node.Member -isnot [StringConstantExpressionAst]) { return 'dynamic-member' }
        if ($Node.Member.Value -ieq 'Start') { return 'member-Start' }
        return $null
    }
    if ($Node -is [TypeExpressionAst] -or $Node -is [TypeConstraintAst]) {
        if ($Node.TypeName.FullName -match '(^|\.)(Process|ProcessStartInfo|wmiclass|wmi|ManagementClass)$') { return 'process-type' }
    }
    return $null
}
function Get-LaunchKind($Node, [string[]]$AllowNames, [string[]]$AllowedDotSource) {
    $primitive = Get-Primitive $Node
    if ($primitive) { return $primitive }
    if ($Node -isnot [CommandAst]) { return $null }
    if ($Node.InvocationOperator -eq [TokenKind]::Dot) {
        if ($AllowedDotSource -ccontains $Node.Extent.Text) { return $null }
        return 'dot-source'
    }
    $name = $Node.GetCommandName()
    if (-not $name) { return 'dynamic-command' }
    if ($AllowNames -notcontains $name) { return 'command-not-on-the-allowlist' }
    return $null
}
function ConvertTo-Row($Node, [string]$Kind) {
    $text = ($Node.Extent.Text -replace '\s+', ' ')
    return [ordered]@{ kind = $Kind; line = $Node.Extent.StartLineNumber; text = $text.Substring(0, [Math]::Min(120, $text.Length)) }
}
function Get-ProcessHelpers($Ast) {
    $functions = @($Ast.FindAll({ param($n) $n -is [FunctionDefinitionAst] }, $true))
    $names = @($functions | ForEach-Object { $_.Name })
    $starts = @{}
    foreach ($f in $functions) {
        foreach ($n in $f.Body.FindAll({ param($x) $true }, $true)) {
            $bare = ($n -is [CommandAst]) -and $n.GetCommandName() -and ($n.GetCommandName() -notmatch '-') -and ($names -notcontains $n.GetCommandName())
            $cmdlet = ($n -is [CommandAst]) -and ($n.GetCommandName() -in @('Start-Process', 'Invoke-CimMethod', 'Invoke-WmiMethod', 'Start-Job', 'Start-ThreadJob'))
            if ($bare -or $cmdlet -or (Get-Primitive $n)) { $starts[$f.Name] = $true; break }
        }
    }
    do {
        $grew = $false
        foreach ($f in $functions) {
            if ($starts.ContainsKey($f.Name)) { continue }
            foreach ($c in $f.Body.FindAll({ param($x) $x -is [CommandAst] }, $true)) {
                if ($c.GetCommandName() -and $starts.ContainsKey($c.GetCommandName())) { $starts[$f.Name] = $true; $grew = $true; break }
            }
        }
    } while ($grew)
    return @($starts.Keys | Sort-Object)
}

$out = [ordered]@{}
$lintCache = @{}
foreach ($case in @(Get-ChildItem -LiteralPath $CaseRoot -Directory)) {
    $tokens = $null; $errors = $null
    $ast = [Parser]::ParseFile((Join-Path $case.FullName 'Invoke-Lane.ps1'), [ref]$tokens, [ref]$errors)
    $begin = @($tokens | Where-Object { $_.Kind -eq 'Comment' -and $_.Text.Trim() -ceq '# LANE-CHILD-ERROR-MODE-BEGIN' })
    $end = @($tokens | Where-Object { $_.Kind -eq 'Comment' -and $_.Text.Trim() -ceq '# LANE-CHILD-ERROR-MODE-END' })
    $beginAt = if ($begin.Count -eq 1) { $begin[0].Extent.StartOffset } else { -1 }
    $endAt = if ($end.Count -eq 1) { $end[0].Extent.StartOffset } else { -1 }
    $top = @($ast.EndBlock.Statements)
    $gates = @($top | Where-Object { $_ -is [IfStatementAst] -and $_.Extent.Text.Contains('local-playback-prompt-refused') })
    $laneTable = @($top | Where-Object { $_ -is [AssignmentStatementAst] -and $_.Left.Extent.Text -ceq '$LANES' })
    $blockStatements = @($top | Where-Object { $beginAt -ge 0 -and $endAt -ge 0 -and $_.Extent.StartOffset -gt $beginAt -and $_.Extent.EndOffset -lt $endAt } | ForEach-Object { $_.Extent.Text })
    $launches = New-Object System.Collections.Generic.List[object]
    # Only the param block and the top-level statements that start ahead of BEGIN can hold a launch ahead of it, which skips the thousands of lines below.
    # With no usable BEGIN marker nothing is scanned here; the marker check reports that case.
    $roots = @($top | Where-Object { $_ -isnot [FunctionDefinitionAst] -and $_.Extent.StartOffset -lt $beginAt })
    foreach ($root in $roots) {
        foreach ($n in $root.FindAll({ param($x) $true }, $true)) {
            if ($n.Extent.StartOffset -ge $beginAt -or (Test-InsideFunction $n)) { continue }
            $kind = Get-LaunchKind $n $allow @('. $localPlaybackLint')
            if ($kind) { $launches.Add((ConvertTo-Row $n $kind)) }
        }
    }
    # These run ahead of the block wherever they sit in the text: the param defaults, a begin or process block, and a trap, which fires from anywhere in its scope.
    $early = @($ast.ParamBlock, $ast.DynamicParamBlock, $ast.BeginBlock, $ast.ProcessBlock) + @($ast.EndBlock.Traps)
    foreach ($root in @($early | Where-Object { $null -ne $_ })) {
        foreach ($n in $root.FindAll({ param($x) $true }, $true)) {
            if (Test-InsideFunction $n) { continue }
            $kind = Get-LaunchKind $n $allow @()
            if ($kind) { $launches.Add((ConvertTo-Row $n $kind)) }
        }
    }
    # Inside the block only its own Add-Type and its warning may run: anything else could start ahead of SetErrorMode, and the inheritance probes would not see it.
    foreach ($statement in @($top | Where-Object { $beginAt -ge 0 -and $endAt -ge 0 -and $_.Extent.StartOffset -gt $beginAt -and $_.Extent.EndOffset -lt $endAt })) {
        foreach ($n in $statement.FindAll({ param($x) $true }, $true)) {
            $kind = Get-LaunchKind $n @('Add-Type', 'Write-Warning') @()
            if ($kind) { $launches.Add((ConvertTo-Row $n "in-the-block:$kind")) }
        }
    }
    # Most cases share one lint text, so it is read once per distinct text.
    $lintPath = Join-Path $case.FullName 'lane-local-playback-lint.ps1'
    $lintText = Get-Content -LiteralPath $lintPath -Raw
    if (-not $lintCache.ContainsKey($lintText)) {
        $lintTokens = $null; $lintErrors = $null
        $lint = [Parser]::ParseFile($lintPath, [ref]$lintTokens, [ref]$lintErrors)
        $lintFunctions = @($lint.FindAll({ param($x) $x -is [FunctionDefinitionAst] }, $true) | ForEach-Object { $_.Name })
        $lintLaunches = New-Object System.Collections.Generic.List[object]
        $lintNodes = $lint.FindAll({ param($x) $x -is [CommandAst] -or $x -is [InvokeMemberExpressionAst] -or $x -is [TypeExpressionAst] -or $x -is [TypeConstraintAst] }, $true)
        foreach ($n in $lintNodes) {
            $kind = Get-LaunchKind $n @($lintAllow + $lintFunctions) @()
            if ($kind) { $lintLaunches.Add((ConvertTo-Row $n $kind)) }
        }
        $lintCache[$lintText] = @{
            errors = @($lintErrors | ForEach-Object { $_.Message })
            launches = $lintLaunches.ToArray()
            top = @($lint.EndBlock.Statements | Where-Object { $_ -isnot [FunctionDefinitionAst] -and $_ -isnot [AssignmentStatementAst] } | ForEach-Object { ConvertTo-Row $_ 'lint-top-level-statement' })
        }
    }
    $lintResult = $lintCache[$lintText]
    $out[$case.Name] = [ordered]@{
        parseErrors = @($errors | ForEach-Object { $_.Message }) + @($lintResult.errors)
        beginCount = $begin.Count; endCount = $end.Count; beginAt = $beginAt; endAt = $endAt
        gateCount = $gates.Count; gateEnd = if ($gates.Count -eq 1) { $gates[0].Extent.EndOffset } else { -1 }
        laneTableAt = if ($laneTable.Count -eq 1) { $laneTable[0].Extent.StartOffset } else { -1 }
        blockStatements = @($blockStatements)
        launches = $launches.ToArray(); lintLaunches = @($lintResult.launches); lintTop = @($lintResult.top)
        helpers = if ($case.Name -ceq 'real') { @(Get-ProcessHelpers $ast) } else { @() }
    }
}
$out | ConvertTo-Json -Depth 6 -Compress
"""


def _lane_launch_scan(tmp_path, cases):
    """Scan {case name: (Invoke-Lane text, lint text)} in one pwsh process. Writes temp copies only; the tracked scripts are never edited."""
    root = tmp_path / "cases"
    for name, (script, lint) in cases.items():
        (root / name).mkdir(parents=True)
        (root / name / "Invoke-Lane.ps1").write_text(script, encoding="utf-8", newline="\n")
        (root / name / "lane-local-playback-lint.ps1").write_text(lint, encoding="utf-8", newline="\n")
    scanner = tmp_path / "scan.ps1"
    scanner.write_text(_LANE_LAUNCH_SCANNER, encoding="ascii", newline="\n")
    allow, lint_allow = tmp_path / "allow.txt", tmp_path / "lint-allow.txt"
    allow.write_text("\n".join(LANE_PRE_BLOCK_COMMANDS) + "\n", encoding="ascii")
    lint_allow.write_text("\n".join(LANE_LINT_COMMANDS) + "\n", encoding="ascii")
    done = subprocess.run(
        [_LANE_ERROR_MODE_PWSH, "-NoProfile", "-NonInteractive", "-File", str(scanner), "-CaseRoot", str(root),
         "-AllowFile", str(allow), "-LintAllowFile", str(lint_allow)],
        text=True, capture_output=True, timeout=300,
    )
    assert done.returncode == 0, f"the launch scanner failed: {done.stdout!r} {done.stderr!r}"
    return json.loads(done.stdout)


def _lane_order_problems(scan):
    """Every way this script text breaks HUB-VM gate -> error-mode block -> first launch. Empty when the order holds."""
    problems = [f"parse error: {e}" for e in scan["parseErrors"]]
    if scan["beginCount"] != 1 or scan["endCount"] != 1:
        return problems + [f"need exactly one BEGIN and one END marker comment, found {scan['beginCount']} and {scan['endCount']}"]
    if scan["gateCount"] != 1:
        problems.append(f"need exactly one top-level HUB-VM gate, found {scan['gateCount']}")
    elif scan["gateEnd"] >= scan["beginAt"]:
        problems.append("block ahead of the gate: a refused prompt must reach the refusal before any Add-Type, and on Windows PowerShell 5.1 Add-Type can start csc.exe")
    if scan["laneTableAt"] != -1 and scan["endAt"] >= scan["laneTableAt"]:
        problems.append("block below the lane table")
    statements = scan["blockStatements"]
    # Exactly one top-level statement, so a block wrapped in `if ($false) { ... }` (no top-level statement left between the markers) cannot pass.
    if len(statements) != 1 or not statements[0].startswith(LANE_ERROR_MODE_GUARD) or "SetErrorMode" not in statements[0]:
        problems.append(f"the markers must hold one top-level `{LANE_ERROR_MODE_GUARD}` statement that calls SetErrorMode")
    problems += [f"launch ahead of the block ({r['kind']}) at line {r['line']}: {r['text']}" for r in scan["launches"]]
    problems += [f"launch in the dot-sourced lint ({r['kind']}) at line {r['line']}: {r['text']}" for r in scan["lintLaunches"]]
    problems += [f"the lint runs a statement when dot-sourced, at line {r['line']}: {r['text']}" for r in scan["lintTop"]]
    return problems


_lane_scanner_only = pytest.mark.skipif(_LANE_ERROR_MODE_PWSH is None, reason="the launch scanner reads PowerShell's own AST and needs pwsh")


def _lane_sources():
    lint = LANE_RUNNER.parent / "lane-local-playback-lint.ps1"
    return LANE_RUNNER.read_text(encoding="utf-8").replace("\r\n", "\n"), lint.read_text(encoding="utf-8").replace("\r\n", "\n")


@_lane_scanner_only
def test_invoke_lane_sets_the_error_mode_before_it_starts_any_child(tmp_path):
    script, lint = _lane_sources()
    scan = _lane_launch_scan(tmp_path, {"real": (script, lint)})["real"]
    assert _lane_order_problems(scan) == [], "Invoke-Lane must run the HUB-VM gate, then the error-mode block, then its first launch"
    assert "SetErrorMode" in _lane_error_mode_block(LANE_RUNNER)


def _lane_order_mutants(script, lint, helpers):
    """(texts the pin must refuse, texts it must accept), each a (script, lint) pair. `helpers` is what the scanner derived from the script."""
    begin_marker, end_marker = "# LANE-CHILD-ERROR-MODE-BEGIN\n", "# LANE-CHILD-ERROR-MODE-END\n"

    def ahead(statement):
        return script.replace(begin_marker, statement + "\n" + begin_marker, 1), lint

    block = script[script.index(begin_marker):script.index(end_marker) + len(end_marker)]
    without_block = script.replace(block, "", 1)
    strict = "Set-StrictMode -Version Latest\n"
    gate_test = "if (Test-HubHost) {\n"
    mutants = {
        "native-call-operator": ahead("& git --version"),
        "native-call-operator-variable": ahead("& $env:ComSpec /c ver"),
        "native-bare": ahead("git --version"),
        "native-at-the-top": (script.replace(strict, strict + "& git --version\n", 1), lint),
        "native-inside-the-gate": (script.replace(gate_test, gate_test + "    & git --version\n", 1), lint),
        "native-in-a-param-default": (script.replace("[string]$PromptFile,", "[string]$PromptFile = (& git --version),", 1), lint),
        "process-start": ahead("[System.Diagnostics.Process]::Start('git')"),
        "process-start-info": ahead("$p = [System.Diagnostics.ProcessStartInfo]::new()"),
        "start-process": ahead("Start-Process git"),
        "wmi": ahead("Invoke-CimMethod -ClassName Win32_Process -MethodName Create"),
        "add-type": ahead("Add-Type -TypeDefinition 'public class X {}'"),
        "block-at-the-r1-position": (without_block.replace(strict, strict + block, 1), lint),
        "block-below-the-lane-table": (without_block.replace("# Absolute launcher paths.", block + "# Absolute launcher paths.", 1), lint),
        "block-disabled": (script.replace(begin_marker, "if ($false) {\n" + begin_marker, 1).replace(end_marker, end_marker + "}\n", 1), lint),
        "block-without-the-guard": (script.replace(LANE_ERROR_MODE_GUARD, "if ($true) {", 1), lint),
        "block-guard-reads-only-the-environment": (script.replace(LANE_ERROR_MODE_GUARD, "if ($env:OS -eq 'Windows_NT') {", 1), lint),
        "native-inside-the-block": (script.replace("    try {\n        if (-not ('LaneChildErrorMode'", "    try {\n        & git --version\n        if (-not ('LaneChildErrorMode'", 1), lint),
        "native-in-a-begin-block": (script.replace("\n)\n\n$ErrorActionPreference = 'Stop'\n", "\n)\n\nbegin { & git --version }\nend {\n$ErrorActionPreference = 'Stop'\n", 1) + "\n}\n", lint),
        "native-in-a-trap": (script.replace(strict, strict + "trap { & git --version; break }\n", 1), lint),
        "native-in-a-trap-below-the-block": (script.replace("# Absolute launcher paths.", "trap { & git --version; break }\n# Absolute launcher paths.", 1), lint),
        "marker-duplicated": ahead(end_marker.strip()),
        "lint-launch-in-test-hubhost": (script, lint.replace("    $cfg = if ($HostsFile)", "    & git --version\n    $cfg = if ($HostsFile)", 1)),
        "lint-runs-when-dot-sourced": (script, lint + "\nWrite-Output 'dot-source time'\n"),
    }
    for helper in helpers:
        mutants[f"helper-{helper}"] = ahead(f"{helper} -Anything 'x'")
    not_launches = {
        "line-comment": ahead("# & git --version; Start-Process git; [System.Diagnostics.Process]::Start('git')"),
        "block-comment": ahead("<# & git --version\nInvoke-GitCaptureUtf8 'x' #>"),
        "string": ahead("$note = '& git --version; Start-Process git'"),
        "here-string": ahead("$note = @'\n& git --version\nStart-Process git\n'@"),
        "function-definition": ahead("function Get-Later { & git --version; Start-Process git; [System.Diagnostics.Process]::Start('git'); Invoke-GitCaptureUtf8 'x' @('y') }"),
    }
    return mutants, not_launches


@_lane_scanner_only
def test_invoke_lane_error_mode_pin_catches_each_launch_ahead_of_the_block(tmp_path):
    """Each mutation runs on a temp copy of the script text; the tracked script is never edited."""
    script, lint = _lane_sources()
    helpers = _lane_launch_scan(tmp_path / "derive", {"real": (script, lint)})["real"]["helpers"]
    # A floor, so a broken derivation cannot empty the helper rows and pass with nothing tested. The rows themselves come from the script.
    assert {"Invoke-GitCaptureUtf8", "Get-CodexCliVersion", "Get-CodexMcpDisableArgs", "Resolve-CodexModelTier"} <= set(helpers), helpers
    mutants, not_launches = _lane_order_mutants(script, lint, helpers)
    for name, source in {**mutants, **not_launches}.items():
        assert source != (script, lint), f"mutation {name} changed nothing; re-pin its anchor"
    scans = _lane_launch_scan(tmp_path, {**mutants, **not_launches})
    assert scans.keys() == {**mutants, **not_launches}.keys()
    # A row that does not parse proves nothing: it would be refused for the parse error, not for the launch it names.
    unparsed = {name: scan["parseErrors"] for name, scan in scans.items() if scan["parseErrors"]}
    assert unparsed == {}, "a mutation must still be valid PowerShell"
    survivors =[name for name in mutants if not _lane_order_problems(scans[name])]
    assert survivors == [], f"these mutations passed the pin: {survivors}"
    false_alarms = {name: _lane_order_problems(scans[name]) for name in not_launches if _lane_order_problems(scans[name])}
    assert false_alarms == {}, "a comment, a string or a function definition is not a launch"


# --- LANE-CHILD-LOADER-DIALOG-CODEX-SANDBOX-1: the codex lane's children must find the MinGW runtime DLLs ----------
# MEASURED 2026-11-06 (System log, source 'Application Popup'): green2.exe 09:56:51Z and red.exe 09:57:28Z raised "libstdc++-6.dll / libgcc_s_seh-1.dll was
# not found" on the owner's desktop AFTER the error-mode fix above merged. The codex sandbox's spawn does not carry that mode to the commands it runs, so the
# mode cannot be the only defence. The lane's environment now also ends in the MinGW bin directory, so a MinGW-built exe finds its DLLs and never reaches the
# loader failure that raises the box. The seam is Add-CodexLaneRuntimePath, extracted from the script text; nothing here starts codex or an exe without DLLs.
_CODEX_RUNTIME_PATH_PWSH = shutil.which("pwsh")
codex_runtime_path_only = pytest.mark.skipif(
    sys.platform != "win32" or _CODEX_RUNTIME_PATH_PWSH is None,
    reason="the function admits only Windows fully qualified directories (X:\\... or \\\\server\\...) and needs pwsh to run",
)


def _ps_quote(value):
    """A value inside a PowerShell single-quoted literal."""
    return str(value).replace("'", "''")


def _free_drive_letter():
    for letter in "ZYXWVUTSRQPONMLKJIHGFED":
        if not os.path.exists(f"{letter}:\\"):
            return letter
    pytest.skip("no unused drive letter to stand in for a retired toolchain drive")


def _codex_runtime_path_run(tmp_path, call, env=None, cwd=None):
    """Extract Add-CodexLaneRuntimePath from Invoke-Lane.ps1 by AST, run `call` against a fresh ProcessStartInfo, print its PATH= line."""
    driver = tmp_path / "driver.ps1"
    driver.write_text(
        "param([string]$Script)\n"
        "$ErrorActionPreference = 'Stop'\n"
        "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)\n"  # a U+00AD in PATH must round-trip to the assertion
        "$tokens = $null; $errors = $null\n"
        "$ast = [System.Management.Automation.Language.Parser]::ParseFile($Script, [ref]$tokens, [ref]$errors)\n"
        "$fn = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Add-CodexLaneRuntimePath' }, $true))\n"
        "if ($fn.Count -ne 1) { Write-Output 'MISSING-FUNCTION'; exit 3 }\n"
        ". ([scriptblock]::Create($fn[0].Extent.Text))\n"
        "$psi = [System.Diagnostics.ProcessStartInfo]::new()\n"
        + call
        + "\n'PATH=' + [string]$psi.Environment['PATH']\n",
        encoding="utf-8-sig",  # a non-ASCII tmp_path (an accented profile name) must not break the harness
    )
    return subprocess.run(
        [_CODEX_RUNTIME_PATH_PWSH, "-NoProfile", "-NonInteractive", "-File", str(driver), str(LANE_RUNNER)],
        text=True, encoding="utf-8", capture_output=True, timeout=120, env=env, cwd=cwd,
    )


def _codex_runtime_path_field(done, name):
    assert done.returncode == 0, f"probe failed: {done.stdout!r} {done.stderr!r}"
    m = re.search(rf"^{name}=(.*)$", done.stdout, re.M)
    assert m, f"no {name}= line: {done.stdout!r}"
    return m.group(1).strip(" \t\r\n")  # NOT .strip(): that also removes U+00A0, which a path may legally end in (adversary A1 on 6a05d587)


@codex_runtime_path_only
def test_codex_lane_environment_ends_in_the_mingw_bin_directory(tmp_path):
    mingw = tmp_path / "mingw" / "bin"
    mingw.mkdir(parents=True)
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first;C:\\second'\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(mingw)}'))",
    )
    path = _codex_runtime_path_field(done, "PATH")
    # APPENDED: tools already on PATH (git, python, pwsh) keep resolving to what they resolved to before.
    assert path == f"C:\\first;C:\\second;{mingw}", path


@codex_runtime_path_only
def test_codex_lane_runtime_path_appends_a_missing_directory_once_and_never_duplicates(tmp_path):
    # r3 (hub ruling): the existence lookup is gone. A missing directory on PATH is harmless (the loader skips it), and the lookup was the source of 12
    # introduced findings across r1/r2. So a candidate is appended whether or not it exists, once, and never when an equivalent spelling is already there.
    present = tmp_path / "bin"
    present.mkdir()
    absent = tmp_path / "no-such-dir"
    # The drive letter is the one part of a path whose case never matters, so it is the one part that is folded (adversary A1 on ff7ec6c5: C:\case may be
    # a case-sensitive directory); everything after it is compared exactly.
    inherited = str(present)[0].swapcase() + str(present)[1:] + "\\"
    done = _codex_runtime_path_run(
        tmp_path,
        f"$psi.Environment['PATH'] = 'C:\\first;' + '{_ps_quote(inherited)}'\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(absent)}', '{_ps_quote(present)}', '{_ps_quote(present)}', '{_ps_quote(absent)}'))",
    )
    path = _codex_runtime_path_field(done, "PATH")
    # `present` is already there under another drive-letter case and a trailing backslash: not added again. `absent` is added once although it does not exist.
    assert path == f"C:\\first;{inherited};{absent}", path


@codex_runtime_path_only
def test_codex_lane_runtime_path_builds_a_path_when_the_environment_has_none(tmp_path):
    present = tmp_path / "bin"
    present.mkdir()
    done = _codex_runtime_path_run(
        tmp_path,
        "[void]$psi.Environment.Remove('PATH')\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(present)}'))",
    )
    assert _codex_runtime_path_field(done, "PATH") == str(present)


@codex_runtime_path_only
def test_codex_lane_runtime_path_default_candidates_include_mingw_root_bin(tmp_path):
    root = tmp_path / "toolchain"
    (root / "bin").mkdir(parents=True)
    env = {**os.environ, "MINGW_ROOT": str(root)}
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)",
        env=env,
    )
    path = _codex_runtime_path_field(done, "PATH")
    assert path.split(";")[:2] == ["C:\\first", str(root / "bin")], path


@codex_runtime_path_only
def test_codex_lane_runtime_path_survives_a_mingw_root_on_an_absent_drive(tmp_path):
    # Adversary A1 on 6372cc4e: Join-Path threw DriveNotFound for a drive that is gone, which failed the whole lane before codex started. r3: there is no
    # filesystem call at all, so a retired MINGW_ROOT drive costs nothing: no error, no wait, and the candidate is appended like any other.
    drive = _free_drive_letter()
    env = {**os.environ, "MINGW_ROOT": f"{drive}:\\retired-toolchain"}
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n$sw = [System.Diagnostics.Stopwatch]::StartNew()\n"
        "[void](Add-CodexLaneRuntimePath -Psi $psi)\n'ELAPSED_MS=' + [int]$sw.ElapsedMilliseconds",
        env=env,
    )
    path = _codex_runtime_path_field(done, "PATH")
    assert path.split(";")[:2] == ["C:\\first", f"{drive}:\\retired-toolchain\\bin"], path
    assert int(_codex_runtime_path_field(done, "ELAPSED_MS")) < 1000, done.stdout


@codex_runtime_path_only
def test_codex_lane_runtime_path_never_adds_a_relative_directory(tmp_path):
    # Adversary A2 on 6372cc4e: Test-Path judged a relative candidate from the launcher's cwd, but a relative PATH entry is searched from the CHILD's
    # cwd (the lane's WorkDir), where the DLLs are not. A directory is added only when it is fully qualified.
    (tmp_path / "mingw" / "bin").mkdir(parents=True)
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('mingw\\bin', '.\\mingw\\bin', '\\Windows'))",
        cwd=str(tmp_path),
    )
    assert _codex_runtime_path_field(done, "PATH") == "C:\\first"
    env = {**os.environ, "MINGW_ROOT": "mingw"}
    done = _codex_runtime_path_run(
        tmp_path, "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)", env=env, cwd=str(tmp_path),
    )
    path = _codex_runtime_path_field(done, "PATH")
    assert "mingw" not in path.replace("mingw1310_64", ""), path


@codex_runtime_path_only
def test_codex_lane_runtime_path_never_adds_a_directory_that_would_split_into_two_entries(tmp_path):
    # Adversary A1 on e284b182: a directory whose own name holds ';' (C:\toolchains;child\bin) was accepted, then serialized into PATH as
    # C:\toolchains plus a relative child\bin. A name PATH cannot carry intact is skipped.
    odd = tmp_path / "tool;chains" / "bin"
    odd.mkdir(parents=True)
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(odd)}'))",
    )
    assert _codex_runtime_path_field(done, "PATH") == "C:\\first"


@codex_runtime_path_only
def test_codex_lane_runtime_path_treats_slash_spellings_as_one_directory(tmp_path):
    # Adversary A2 (advisory) on e284b182: C:/x/bin and C:\x\bin were both appended. The same directory is added once, and in its backslash spelling.
    present = tmp_path / "bin"
    present.mkdir()
    forward = str(present).replace("\\", "/")
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(forward)}', '{_ps_quote(present)}'))",
    )
    assert _codex_runtime_path_field(done, "PATH") == f"C:\\first;{present}"


@codex_runtime_path_only
def test_codex_lane_runtime_path_treats_slash_spellings_already_on_path_as_present(tmp_path):
    # Adversary A2 on 56281b89: the candidate was normalised ('/' -> '\') but the EXISTING PATH entries were not, so PATH='C:/x/bin/' still got
    # C:\x\bin appended. Both sides of the duplicate check use one normalisation.
    present = tmp_path / "bin"
    present.mkdir()
    forward = str(present).replace("\\", "/")
    start = f"C:\\first;{forward}/"
    done = _codex_runtime_path_run(
        tmp_path,
        f"$psi.Environment['PATH'] = '{_ps_quote(start)}'\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(present)}'))",
    )
    assert _codex_runtime_path_field(done, "PATH") == start


@codex_runtime_path_only
def test_codex_lane_runtime_path_skips_a_unc_directory_by_name(tmp_path):
    # Adversary A1 on 56281b89: a UNC candidate (explicit, or through MINGW_ROOT) is never added. Kept from r1/r2; with the lookup gone it is skipped by name only.
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n"
        "[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('\\\\blackhole-host\\share\\mingw\\bin'))",
    )
    assert _codex_runtime_path_field(done, "PATH") == "C:\\first"
    env = {**os.environ, "MINGW_ROOT": "\\\\blackhole-host\\share\\mingw"}
    done = _codex_runtime_path_run(tmp_path, "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)", env=env)
    assert "blackhole-host" not in _codex_runtime_path_field(done, "PATH")


@codex_runtime_path_only
def test_codex_lane_runtime_path_adds_both_candidates_with_no_filesystem_call_and_no_budget(tmp_path):
    # Adversary A2 on e370ba86: the lookup's budget bounded the wait, not the work (runspace start-up and normalisation sat outside it), so with -TimeoutSec 1
    # elapsed reached 1180 ms and the next launch-budget guard threw. r3: nothing is looked up, so there is no work to budget. Candidates on a drive letter
    # that does not exist (the stand-in for a dead mapped drive) are appended at once, both of them, and the function takes no budget parameter.
    gone = _free_drive_letter()
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n$sw = [System.Diagnostics.Stopwatch]::StartNew()\n"
        f"$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{gone}:\\toolchain\\bin', '{gone}:\\other\\bin'))\n"
        "'ADDED=' + $r.Count\n'ELAPSED_MS=' + [int]$sw.ElapsedMilliseconds",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "2", done.stdout
    assert _codex_runtime_path_field(done, "PATH") == f"C:\\first;{gone}:\\toolchain\\bin;{gone}:\\other\\bin"
    assert int(_codex_runtime_path_field(done, "ELAPSED_MS")) < 1000, done.stdout


def _add_codex_runtime_path_function_text():
    body = LANE_RUNNER.read_text(encoding="utf-8").replace("\r\n", "\n")
    start = body.index("function Add-CodexLaneRuntimePath {")
    end = body.index("\n}\n", start) + 3
    return body[start:end]


def _strip_ps_comments(text):
    return "\n".join(re.sub(r"(?<![`'\"])#.*$", "", line) for line in text.splitlines())


def test_codex_lane_runtime_path_makes_no_filesystem_call_and_creates_no_thread():
    # Adversary A2/A3 on e370ba86 and the hub ruling for r3: the function must not touch the filesystem (a lookup can block in SMB, behind a junction, on
    # a dead mapped drive) and must not create a runspace or thread (an abandoned blocked one keeps the lane process alive: 4845 ms to EXIT). Source shape.
    code = _strip_ps_comments(_add_codex_runtime_path_function_text())
    banned = (
        "RunspaceFactory", "[powershell]::Create", "BeginInvoke", "Start-Job", "Start-ThreadJob", "ForEach-Object -Parallel", "[System.Threading",
        "DriveInfo", "Test-Path", "Get-Item", "Get-ChildItem", "Resolve-Path", "Convert-Path", "Get-PSDrive", "Set-Location", "Push-Location",
        "Directory]::Exists", "File]::Exists", "GetFullPath", "Path]::IsPathRooted", "Join-Path", "Split-Path", "LookupScript", "LookupTimeoutMs", "BudgetMs",
        "Stopwatch", "WaitOne",
    )
    found = [b for b in banned if b.lower() in code.lower()]
    assert not found, f"Add-CodexLaneRuntimePath must not touch the filesystem or create threads; found {found}"


def test_codex_lane_runtime_path_takes_no_lookup_or_budget_parameter():
    code = _add_codex_runtime_path_function_text()
    params = re.search(r"param\((.*?)\n    \)", code, re.S).group(1)
    assert sorted(re.findall(r"\]\s*\$([A-Za-z]+)\b", params)) == ["Candidates", "Psi"], params


def test_codex_lane_runtime_path_compares_path_keys_ordinally():
    # Adversary A1 on e370ba86: a PowerShell hashtable, and the -eq/-ne/-in/-contains operators, compare strings with the current culture, which ignores
    # U+00AD (soft hyphen): a segment holding only U+00AD was `-eq ''` and was dropped, so a nonexistent inherited directory 'X\<U+00AD>\bin' collided with the real
    # 'X\bin'. Path keys live in an ordinal HashSet, and no string operator that can fold a path is left in the function.
    code = _strip_ps_comments(_add_codex_runtime_path_function_text())
    assert "@{}" not in code, "a hashtable folds keys with the culture"
    assert re.search(r"HashSet\[string\]\]::new\(\[(?:System\.)?StringComparer\]::Ordinal\)", code), "the seen-set must be an ordinal HashSet[string]"
    operators = re.findall(r"^.*\s-(?:i?c?eq|i?c?ne|i?c?in|i?c?notin|i?c?contains|i?c?notcontains|i?c?like|i?c?lt|i?c?gt)\b.*$", code, re.M)
    offenders = [ln.strip() for ln in operators if not re.search(r"\.(?:Count|Length)\b|\$null -eq|-eq \$null", ln)]
    assert not offenders, f"culture-sensitive comparison of a path string: {offenders}"
    # -match / -notmatch / -split are case-insensitive: [A-Za-z] under them also accepts U+212A (adversary A2 on ff7ec6c5). Use -cmatch / -cnotmatch.
    insensitive = [ln.strip() for ln in code.splitlines() if re.search(r"\s-(?:i?match|i?notmatch)\b", ln)]
    assert not insensitive, f"a case-insensitive regex operator on a path string: {insensitive}"
    assert "ToLowerInvariant" not in code and "ToLower()" not in code, "no case fold beyond the drive letter"
    # .Trim() with no argument strips every Unicode space, U+00A0 included, which is a legal directory-name character (adversary A1 on 6a05d587).
    assert not re.search(r"\.Trim\(\)", code), "Trim() with no argument alters a path whose name holds a Unicode space"


@codex_runtime_path_only
def test_codex_lane_runtime_path_compares_everything_after_the_drive_letter_exactly(tmp_path):
    # Adversary A1 on ff7ec6c5: with MINGW_ROOT=C:\case\mingw and PATH=...;C:\case\MINGW\bin on a case-sensitive NTFS directory, the ASCII case fold gave the
    # two (different) directories one key and suppressed the usable one. A false "absent" costs a harmless duplicate, a false "present" costs the whole fix,
    # so only the drive letter folds; the rest of the path is compared exactly.
    upper = tmp_path / "CASE" / "bin"
    lower = tmp_path / "case" / "bin"
    done = _codex_runtime_path_run(
        tmp_path,
        f"$psi.Environment['PATH'] = 'C:\\first;{_ps_quote(upper)}'\n"
        f"$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(lower)}'))\n"
        "'ADDED=' + $r.Count",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "1", done.stdout
    assert _codex_runtime_path_field(done, "PATH") == f"C:\\first;{upper};{lower}"
    # the same spelling is still one directory, and so is the drive letter in another case
    done = _codex_runtime_path_run(
        tmp_path,
        f"$psi.Environment['PATH'] = 'C:\\first;{_ps_quote(lower)}'\n"
        f"$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(lower)}'))\n"
        "'ADDED=' + $r.Count",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "0", done.stdout


@codex_runtime_path_only
def test_codex_lane_runtime_path_a_non_ascii_look_alike_is_not_a_drive_letter(tmp_path):
    # Adversary A2 on ff7ec6c5: PowerShell's -match is case-insensitive, so [A-Za-z] also matched U+212A (the Kelvin sign) and the candidate
    # '<KELVIN>:\runtime\bin' was appended although it is not a drive. A drive letter is an ASCII letter, matched case-sensitively.
    kelvin = "\u212a"
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n"
        f"$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{kelvin}:\\runtime\\bin', '{kelvin}:/runtime/bin'))\n"
        "'ADDED=' + $r.Count",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "0", done.stdout
    assert _codex_runtime_path_field(done, "PATH") == "C:\\first"


@codex_runtime_path_only
def test_codex_lane_runtime_path_keeps_a_no_break_space_in_the_configured_root(tmp_path):
    # Adversary A1 on 6a05d587: MINGW_ROOT='C:\toolchains\mingw<U+00A0>' was Trim()med (which strips U+00A0), so the directory the operator configured
    # was replaced by a different one and omitted. U+00A0 is a legal directory-name character; only ASCII blanks around the value are removed.
    nbsp = "\u00a0"
    env = {**os.environ, "MINGW_ROOT": f"C:\\toolchains\\mingw{nbsp}"}
    done = _codex_runtime_path_run(tmp_path, "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)", env=env)
    path = _codex_runtime_path_field(done, "PATH")
    assert path.split(";")[:2] == ["C:\\first", f"C:\\toolchains\\mingw{nbsp}\\bin"], path
    # as an explicit candidate too, ending in U+00A0
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('C:\\x\\bin{nbsp}'))",
    )
    assert _codex_runtime_path_field(done, "PATH") == f"C:\\first;C:\\x\\bin{nbsp}"
    # ASCII blanks around the configured value are still ignored
    env = {**os.environ, "MINGW_ROOT": "  C:\\toolchains\\mingw \t"}
    done = _codex_runtime_path_run(tmp_path, "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)", env=env)
    assert _codex_runtime_path_field(done, "PATH").split(";")[:2] == ["C:\\first", "C:\\toolchains\\mingw\\bin"]


@codex_runtime_path_only
def test_codex_lane_runtime_path_resolves_dot_dot_at_the_root_the_way_windows_does(tmp_path):
    # Adversary A2 on 6a05d587: Windows canonicalises C:\..\toolchain to C:\toolchain (the root has no parent), but the empty-stack '..' branch
    # rejected it, so MINGW_ROOT='C:\..\toolchain' was dropped and the inherited C:\..\toolchain\bin was not recognised as C:\toolchain\bin.
    env = {**os.environ, "MINGW_ROOT": "C:\\..\\toolchain"}
    done = _codex_runtime_path_run(tmp_path, "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)", env=env)
    assert _codex_runtime_path_field(done, "PATH").split(";")[:2] == ["C:\\first", "C:\\toolchain\\bin"]
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first;C:\\..\\toolchain\\bin'\n"
        "$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('C:\\a\\..\\..\\toolchain\\bin'))\n'ADDED=' + $r.Count",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "0", done.stdout


@codex_runtime_path_only
def test_codex_lane_runtime_path_a_soft_hyphen_segment_is_not_the_real_directory(tmp_path):
    # Adversary A1 on e370ba86 (input: PATH 'C:\Qt\Tools\mingw1310_64\<U+00AD>\bin', installed default toolchain, ADDED=0). A segment that is only U+00AD is a
    # different (nonexistent) directory, not an empty segment, so it does not make the real directory look present, and as a candidate it keeps its own spelling.
    present = tmp_path / "bin"
    present.mkdir()
    shy = "\u00ad"
    inherited = f"{tmp_path}\\{shy}\\bin"
    done = _codex_runtime_path_run(
        tmp_path,
        f"$psi.Environment['PATH'] = 'C:\\first;{_ps_quote(inherited)}'\n"
        f"$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(present)}'))\n"
        "'ADDED=' + $r.Count",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "1", done.stdout
    assert _codex_runtime_path_field(done, "PATH") == f"C:\\first;{inherited};{present}"
    # as a candidate it is not collapsed into the real directory
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(inherited)}', '{_ps_quote(present)}'))",
    )
    assert _codex_runtime_path_field(done, "PATH") == f"C:\\first;{inherited};{present}"


@codex_runtime_path_only
def test_codex_lane_runtime_path_compares_names_the_way_the_filesystem_does(tmp_path):
    # Adversary A2 on 834f307b: ToLowerInvariant folds U+212A (the Kelvin sign) to 'k', so an inherited entry '...\Tas<KELVIN>s' was taken for the
    # existing directory '...\Tasks' and the real one was never added. NTFS does not treat them as one name. Only ASCII letters are case-folded;
    # a non-ASCII difference is a different directory (a false "absent" costs a duplicate, a false "present" costs the fix).
    present = tmp_path / "tasks"
    present.mkdir()
    lookalike = str(tmp_path / "tas\u212as")
    done = _codex_runtime_path_run(
        tmp_path,
        f"$psi.Environment['PATH'] = 'C:\\first;{_ps_quote(lookalike)}'\n"
        f"$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(present)}'))\n"
        "'ADDED=' + $r.Count",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "1", done.stdout


@codex_runtime_path_only
def test_codex_lane_runtime_path_does_not_count_a_spelling_the_loader_will_not_match(tmp_path):
    # Adversary A1 on 7688a2a3: PATH='...\bin ' (trailing space) was trimmed into the seen-set, so the usable directory was never added and
    # the DLLs stayed unfound. An inherited entry counts as present only when it is a plain, exact spelling; a false "absent" costs a harmless duplicate,
    # a false "present" costs the whole fix.
    present = tmp_path / "bin"
    present.mkdir()
    for spelling in (f"{present} ", f" {present}", f'"{present}"', f"{present}."):
        start = f"C:\\first;{spelling}"
        done = _codex_runtime_path_run(
            tmp_path,
            f"$psi.Environment['PATH'] = '{_ps_quote(start)}'\n"
            f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(present)}'))",
        )
        assert _codex_runtime_path_field(done, "PATH") == f"{start};{present}", spelling


@codex_runtime_path_only
def test_codex_lane_runtime_path_treats_dot_segments_as_the_directory_they_name(tmp_path):
    # Adversary A3 (advisory, introduced) on 7688a2a3: <dir>\.\bin and <dir>\bin are one directory but were both appended. Dot segments are resolved
    # lexically (Windows does the same before it touches the disk) on the candidate and on the inherited entries, and the directory is added once, resolved.
    present = tmp_path / "bin"
    present.mkdir()
    (tmp_path / "side").mkdir()
    dotted = f"{tmp_path}\\.\\bin"
    parent = f"{tmp_path}\\side\\..\\bin"
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(dotted)}', '{_ps_quote(parent)}', '{_ps_quote(present)}'))",
    )
    assert _codex_runtime_path_field(done, "PATH") == f"C:\\first;{present}"
    start = f"C:\\first;{dotted}"
    done = _codex_runtime_path_run(
        tmp_path,
        f"$psi.Environment['PATH'] = '{_ps_quote(start)}'\n"
        f"[void](Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(present)}'))",
    )
    assert _codex_runtime_path_field(done, "PATH") == start


# r4 (Sol r3 + adversary A1 on 071338fa): the segment checks ran BEFORE a following '..' could remove the segment, so a configured root whose spelling
# merely passes through a bad name (C:\toolchains\discard.\..\mingw) was refused although it names C:\toolchains\mingw. Windows resolves '.' and '..'
# first; so does the function now, and every check (trailing dot or space, reserved character, quote, semicolon) runs over the SURVIVING segments.
_CODEX_DEFAULT_QT_BIN = "C:\\Qt\\Tools\\mingw1310_64\\bin"
_CANCELED_SEGMENTS = {
    "trailing-dot": "discard.",
    "trailing-space": "discard ",
    "semicolon": "dis;card",
    "quote": 'dis"card',
    "reserved-lt": "dis<card",
    "reserved-star": "dis*card",
    "reserved-colon": "dis:card",
}


@codex_runtime_path_only
@pytest.mark.parametrize("bad", list(_CANCELED_SEGMENTS.values()), ids=list(_CANCELED_SEGMENTS))
def test_codex_lane_runtime_path_a_canceled_bad_segment_does_not_refuse_the_configured_root(tmp_path, bad):
    configured = f"C:\\toolchains\\{bad}\\..\\mingw"
    env = {**os.environ, "MINGW_ROOT": configured}
    done = _codex_runtime_path_run(tmp_path, "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)", env=env)
    # the configured toolchain is ADDED, ahead of the default Qt candidate (Sol r3: it was omitted, leaving only the Qt default)
    assert _codex_runtime_path_field(done, "PATH").split(";") == ["C:\\first", "C:\\toolchains\\mingw\\bin", _CODEX_DEFAULT_QT_BIN], done.stdout
    # the same spelling as an explicit candidate, and with the cancelled segment last before '..' at the end
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first'\n"
        f"$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{_ps_quote(f'C:\\toolchains\\mingw\\bin\\{bad}\\..')}'))\n'ADDED=' + $r.Count",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "1", done.stdout
    assert _codex_runtime_path_field(done, "PATH") == "C:\\first;C:\\toolchains\\mingw\\bin"


@codex_runtime_path_only
@pytest.mark.parametrize(
    "surviving",
    ["bad.", "bad ", "ba;d", 'ba"d', "ba<d", "ba>d", "ba|d", "ba?d", "ba*d", "ba:d", "bad\t"],
    ids=["dot", "space", "semicolon", "quote", "lt", "gt", "pipe", "question", "star", "colon", "tab"],
)
def test_codex_lane_runtime_path_a_surviving_bad_segment_is_still_refused(tmp_path, surviving):
    # Control: reducing first must not weaken the checks. A bad segment that is still in the path after '.' and '..' are resolved stays refused,
    # and so does a bad segment sitting before a '..' that removes a DIFFERENT segment.
    # (a trailing ASCII blank on the configured VALUE is trimmed by design, so the bad segment is never the last one here)
    for configured in (f"C:\\toolchains\\{surviving}\\mingw", f"C:\\toolchains\\{surviving}\\x\\..\\mingw", f"C:\\toolchains\\mingw\\{surviving}\\sub"):
        env = {**os.environ, "MINGW_ROOT": configured}
        done = _codex_runtime_path_run(tmp_path, "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)", env=env)
        assert _codex_runtime_path_field(done, "PATH") == f"C:\\first;{_CODEX_DEFAULT_QT_BIN}", configured


@codex_runtime_path_only
def test_codex_lane_runtime_path_dot_dot_above_the_root_clamps_and_relative_and_unc_stay_refused(tmp_path):
    # HUB RULING 20261107T1220Z: '..' above the drive root stays at the root, as Windows canonicalisation does.
    for configured, expected in (
        ("C:\\..\\toolchains\\mingw", "C:\\toolchains\\mingw\\bin"),
        ("C:\\a\\..\\..\\toolchains\\mingw", "C:\\toolchains\\mingw\\bin"),
        ("C:\\x.\\..\\..\\toolchains\\mingw", "C:\\toolchains\\mingw\\bin"),
    ):
        env = {**os.environ, "MINGW_ROOT": configured}
        done = _codex_runtime_path_run(tmp_path, "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)", env=env)
        assert _codex_runtime_path_field(done, "PATH").split(";") == ["C:\\first", expected, _CODEX_DEFAULT_QT_BIN], configured
    # relative and UNC spellings stay refused even when a cancelled segment would reduce them to something plausible
    for configured in ("toolchains\\discard.\\..\\mingw", ".\\toolchains\\mingw", "\\\\host\\share\\discard.\\..\\mingw", "\\toolchains\\mingw"):
        env = {**os.environ, "MINGW_ROOT": configured}
        done = _codex_runtime_path_run(tmp_path, "$psi.Environment['PATH'] = 'C:\\first'\n[void](Add-CodexLaneRuntimePath -Psi $psi)", env=env)
        assert _codex_runtime_path_field(done, "PATH") == f"C:\\first;{_CODEX_DEFAULT_QT_BIN}", configured


@codex_runtime_path_only
def test_codex_lane_runtime_path_an_inherited_entry_is_reduced_before_it_is_checked(tmp_path):
    # Same order for the inherited PATH: C:\toolchains\discard.\..\mingw\bin IS C:\toolchains\mingw\bin, so the directory is present and is not added
    # twice; an inherited entry whose bad segment SURVIVES is not counted as present (a false "absent" costs a duplicate, a false "present" the fix).
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first;C:\\toolchains\\discard.\\..\\mingw\\bin'\n"
        "$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('C:\\toolchains\\mingw\\bin'))\n'ADDED=' + $r.Count",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "0", done.stdout
    done = _codex_runtime_path_run(
        tmp_path,
        "$psi.Environment['PATH'] = 'C:\\first;C:\\toolchains\\mingw.\\bin'\n"
        "$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('C:\\toolchains\\mingw\\bin'))\n'ADDED=' + $r.Count",
    )
    assert _codex_runtime_path_field(done, "ADDED") == "1", done.stdout
    assert _codex_runtime_path_field(done, "PATH") == "C:\\first;C:\\toolchains\\mingw.\\bin;C:\\toolchains\\mingw\\bin"


@codex_runtime_path_only
def test_codex_lane_runtime_path_an_inherited_entry_the_loader_cannot_use_does_not_count_as_present(tmp_path):
    # Adversary A1 on fb022797 (introduced, major): reduction made 'C:\Qt\Tools\mingw1310_64\bin\' + '.\' * 16330 (a 32 KB spelling) look like the
    # canonical directory, so the usable candidate was suppressed (ADDED=0) while LoadLibraryExW fails on the raw string. The raw spelling must stay within
    # what a loader search entry can be: an entry plus '\' plus the longest runtime DLL name (libgcc_s_seh-1.dll, 18 characters) within MAX_PATH. A longer
    # spelling is treated as absent (a duplicate costs 30 bytes; a false "present" costs the fix).
    base = "C:\\Qt\\Tools\\mingw1310_64\\bin"
    padded = base + "\\" + ".\\" * 16330
    env = {**os.environ, "MINGW_ROOT": ""}
    done = _codex_runtime_path_run(
        tmp_path,
        f"$psi.Environment['PATH'] = 'C:\\Program Files\\nodejs;C:\\Windows\\System32;{padded}'\n"
        "$r = @(Add-CodexLaneRuntimePath -Psi $psi)\n'ADDED=' + $r.Count",
        env=env,
    )
    assert _codex_runtime_path_field(done, "ADDED") == "1", done.stdout
    assert _codex_runtime_path_field(done, "PATH").endswith(f";{base}"), done.stdout
    # the boundary: 240 characters is still a spelling the loader can use, 241 is not
    for pad_len, added in ((240, "0"), (241, "1")):
        k, extra = divmod(pad_len - (len(base) + 1), 2)
        entry = base + "\\" + ".\\" * k + ("." if extra else "")
        assert len(entry) == pad_len, (len(entry), pad_len)
        done = _codex_runtime_path_run(
            tmp_path,
            f"$psi.Environment['PATH'] = 'C:\\first;{entry}'\n"
            f"$r = @(Add-CodexLaneRuntimePath -Psi $psi -Candidates @('{base}'))\n'ADDED=' + $r.Count",
        )
        assert _codex_runtime_path_field(done, "ADDED") == added, (pad_len, done.stdout)


def test_codex_lane_runtime_path_is_wired_into_the_codex_child_only():
    body = LANE_RUNNER.read_text(encoding="utf-8").replace("\r\n", "\n")
    assert "function Add-CodexLaneRuntimePath" in body, "Invoke-Lane lacks Add-CodexLaneRuntimePath"
    calls = [m.start() for m in re.finditer(r"^\s*\$\w+ = @\(Add-CodexLaneRuntimePath -Psi \$psi\)", body, re.M)]
    assert len(calls) == 1, f"expected exactly one call on the lane child's $psi, found {len(calls)}"
    guard = "if ($cfg.engine -eq 'codex') {"
    window = body[max(0, calls[0] - 900):calls[0]]
    assert guard in window, "the call must sit inside `if ($cfg.engine -eq 'codex')`: the claude lane's environment is unchanged"
    # r3: no lookup, so no budget: the call takes nothing but the child's $psi and cannot be the reason a launch-budget check throws.
    assert "-BudgetMs" not in body[calls[0]:calls[0] + 200] and "codexRuntimeBudgetMs" not in body, "the call must carry no lookup budget"
    # After the child's $psi exists and before its streams are redirected, i.e. before anything can start it.
    created = body.index("$psi = [System.Diagnostics.ProcessStartInfo]::new()\n$psi.WorkingDirectory")
    redirected = body.index("$psi.RedirectStandardInput  = $true")
    assert created < calls[0] < redirected, "the call must run between the lane child's $psi creation and its stream redirection"


def test_invoke_lane_marks_only_the_claude_child_as_a_fleet_lane():
    # KEY-VERDICT-OVERWRITTEN-BY-ROTATION-CHECKPOINT-1. The user-level Stop hook usage-guard.py skips
    # its rotation-checkpoint block when MLV_FLEET_LANE is set; without it a headless lane takes one more
    # turn and --output-format json reports only that turn as `result`, overwriting the verdict.
    body = LANE_RUNNER.read_text(encoding="utf-8").replace("\r\n", "\n")
    assert (
        "if ($cfg.engine -eq 'claude') {\n    $psi.Environment['MLV_FLEET_LANE'] = '1'\n}" in body
    ), "Invoke-Lane must set MLV_FLEET_LANE=1 on the claude child only; the codex path is unchanged"
    assert body.count("MLV_FLEET_LANE") == 1
    # The variable reaches the hook only if the contained host does not replace the provider's environment.
    start = body.index("$hostSource = @'")
    host = body[start:body.index("\n'@", start)]
    assert ".Environment" not in host, "the contained host must let the provider inherit its environment"
    # NA-3 prefixes: the new name must not be one of them.
    assert not "MLV_FLEET_LANE".startswith(("ANTHROPIC_", "OPENAI_", "CLAUDE_CODE_"))


def test_invoke_lane_child_processes_open_no_console_window_and_read_utf8():
    # INVOKE-LANE-CREATENOWINDOW-1. These three lines lived only as an uncommitted edit in the canonical
    # checkout, so a checkout or rotation would have silently reverted them.
    body = LANE_RUNNER.read_text(encoding="utf-8").replace("\r\n", "\n")
    start = body.index("function Invoke-GitCaptureUtf8(")
    git = body[start:body.index("\n}\n", start)]
    assert "$psi.CreateNoWindow = $true" in git, "each git capture must not flash a console window"
    start = body.index("$hostSource = @'")
    host = body[start:body.index("\n'@", start)]
    assert "$p.CreateNoWindow=$true" in host, "the claude child must not open a console window"
    assert "[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false)" in host, (
        "the host must write UTF-8 without a BOM to the pipe the lane reads"
    )


def test_the_timeout_code_matches_the_taxonomy_the_repo_already_uses():
    # boundedRunnerExitCodes already fixes timeout=124; a second private meaning for the same
    # condition is how two tools end up disagreeing about one event.
    config = json.loads((ROOT / "closeout.config.json").read_text(encoding="utf-8"))
    # The taxonomy lives under `locking`, not at the top level. Found by searching the config
    # rather than assuming: the first version of this test guessed the top level, and a test that
    # skips is a test that never fired.
    codes = config["locking"]["boundedRunnerExitCodes"]
    assert int(codes["timeout"]) == 124
    assert "-1      { 124 }" in LANE_RUNNER.read_text(encoding="utf-8")

DISPATCHER = ROOT / "tools" / "coordination" / "Invoke-Workstream.ps1"


def run_dispatcher(tmp_path, items, *extra):
    """Run the real dispatcher against a synthetic queue fixture, -DryRun and
    -NoLandingProbe so it never calls gh or Invoke-Lane.ps1 for real. Uses -QueuePath,
    which exists precisely so a fixture queue can be substituted (the script refuses to
    ever mutate the canonical one). A successful (non-empty-candidates) run still writes
    a real prompt file under the live repo's .claude-state\\fleet-runs\\prompts\\ -- that
    is the dispatcher's normal side effect even under -DryRun -- so the caller must clean
    up any path reported on a "WORKSTREAM: prompt=" line.
    """
    queue_path = tmp_path / "queue.json"
    queue_path.write_text(json.dumps({"schema": "dual-lane-queue.v1", "note": "test fixture", "items": items}))
    result = subprocess.run(
        [
            "pwsh.exe", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", str(DISPATCHER), "-QueuePath", str(queue_path), "-NoLandingProbe", "-DryRun", *extra,
        ],
        text=True, capture_output=True,
    )
    prompt_path = None
    for line in result.stdout.splitlines():
        if line.startswith("WORKSTREAM: prompt="):
            prompt_path = Path(line.split("=", 1)[1].strip())
    if prompt_path and prompt_path.exists():
        prompt_path.unlink()
    return result


def test_booked_card_is_reported_not_dispatched():
    """B2-TOOLING-BASELINE (state=booked) burned a dispatch slot on 2026-09-05: the old
    $Terminal blocklist did not name 'booked', so it was treated as ordinary live work.
    queue.json's own note defines 'booked' as "named trigger, not schedulable". A card in
    that state must be reported via a NOT-SCHEDULABLE line and must never be selected,
    even when it is the only candidate on its track."""
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        tmp_path = Path(td)
        result = run_dispatcher(
            tmp_path,
            [{"id": "TEST-BOOKED-1", "state": "booked", "track": "factory", "priority": 1}],
            "-Track", "factory",
        )
        assert "NOT-SCHEDULABLE card=TEST-BOOKED-1 state=booked" in result.stdout
        assert "WORKSTREAM: track=factory card=TEST-BOOKED-1" not in result.stdout
        assert result.returncode != 0


def test_queued_card_on_a_track_is_still_dispatched():
    """Control for the rule above: a card in a genuinely schedulable state (queued) with
    a real track must still be picked and dry-run dispatched, so the allowlist does not
    over-exclude ordinary live work."""
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        tmp_path = Path(td)
        result = run_dispatcher(
            tmp_path,
            [{"id": "TEST-QUEUED-1", "state": "queued", "track": "factory", "priority": 1}],
            "-Track", "factory",
        )
        assert "WORKSTREAM: NOT-SCHEDULABLE" not in result.stdout
        assert "WORKSTREAM: track=factory card=TEST-QUEUED-1" in result.stdout
        assert result.returncode == 0


def test_untracked_card_is_not_auto_selected():
    """Root cause of the same defect: Get-Track returns 'UNSET' for a card with no track,
    and the default -Track auto pool never filtered by track at all, so an untracked card
    was always a candidate once the tracked pools ran dry. A schedulable-state card with
    no track (queue field) must be reported and skipped under the default auto selection."""
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        tmp_path = Path(td)
        result = run_dispatcher(
            tmp_path,
            [{"id": "TEST-UNTRACKED-1", "state": "queued", "priority": 1}],
        )
        assert "NOT-SCHEDULABLE card=TEST-UNTRACKED-1" in result.stdout
        assert "no-board-track-set" in result.stdout
        assert "WORKSTREAM: track=" not in result.stdout
        assert result.returncode != 0


def test_dispatched_untracked_target_state_is_still_schedulable():
    """'dispatched-untracked-target' is a REAL state already live in the board's queue
    (SIDECAR-COVERAGE-1, track=factory, priority=7, owner=codex) - its own stateReason
    explains that "untracked" means the deliverable is gitignored and has no gate, which
    is unrelated to whether this script's `track` field is set. Excluding this state from
    the allowlist would silently strand a card a lane genuinely still owns, which is the
    exact class of defect this fix exists to remove, just aimed at a different card."""
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        tmp_path = Path(td)
        result = run_dispatcher(
            tmp_path,
            [{"id": "TEST-DUT-1", "state": "dispatched-untracked-target", "track": "factory", "priority": 7}],
            "-Track", "factory",
        )
        assert "WORKSTREAM: NOT-SCHEDULABLE" not in result.stdout
        assert "WORKSTREAM: track=factory card=TEST-DUT-1" in result.stdout
        assert result.returncode == 0


def test_explicit_track_unset_still_dispatches_an_untracked_card():
    """Control for the rule above: Invoke-WorkstreamLoop.ps1 rotates through '-Track UNSET'
    on purpose as its own named track, so an explicit request for the UNSET pool must keep
    working even though the default AUTO pool now excludes it."""
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        tmp_path = Path(td)
        result = run_dispatcher(
            tmp_path,
            [{"id": "TEST-UNTRACKED-2", "state": "queued", "priority": 1}],
            "-Track", "UNSET",
        )
        assert "WORKSTREAM: NOT-SCHEDULABLE" not in result.stdout
        assert "WORKSTREAM: track=UNSET card=TEST-UNTRACKED-2" in result.stdout
        assert result.returncode == 0


# --- queue-derive.ps1: the ref it MEASURES AGAINST must not itself be stale -----------------
# Every finding is "is <sha> an ancestor of -MasterRef". A -MasterRef behind its own upstream does
# not make the tool fail, it makes it QUIETLY WRONG in both directions. Measured 2026-09-05: the
# board's local `master` was 5 behind `fork/master`, so c043f6fc -- the commit that landed
# B2-TOOLING-BASELINE -- was not an ancestor of `master` while being one of `fork/master`. It was
# fast-forwarded by hand at 07:05Z and was behind AGAIN by 13:41Z. A hand fix is not a fix.

def stale_ref_repo(tmp_path):
    """A clone whose local branch is strictly BEHIND its upstream -- the exact live defect."""
    origin = tmp_path / "origin"
    origin.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "main"], cwd=origin, check=True)
    subprocess.run(["git", "config", "user.email", "t@e.com"], cwd=origin, check=True)
    subprocess.run(["git", "config", "user.name", "T"], cwd=origin, check=True)
    (origin / "f.txt").write_text("one")
    subprocess.run(["git", "add", "-A"], cwd=origin, check=True)
    subprocess.run(["git", "commit", "-qm", "one"], cwd=origin, check=True)

    clone = tmp_path / "clone"
    subprocess.run(["git", "clone", "-q", str(origin), str(clone)], check=True)
    subprocess.run(["git", "config", "user.email", "t@e.com"], cwd=clone, check=True)
    subprocess.run(["git", "config", "user.name", "T"], cwd=clone, check=True)

    # origin moves on; the clone fetches, so origin/main ends up ahead of the clone's own main.
    for n in ("two", "three"):
        (origin / "f.txt").write_text(n)
        subprocess.run(["git", "commit", "-qam", n], cwd=origin, check=True)
    subprocess.run(["git", "fetch", "-q"], cwd=clone, check=True)

    queue = tmp_path / "queue.json"
    queue.write_text(json.dumps({"schema": "dual-lane-queue.v1", "items": []}))
    return clone, queue


def run_derive(clone, queue, ref, extra_env=None):
    e = dict(os.environ)
    # We run the branch's own copy of the script, which by construction differs from fork/master
    # while the PR is open; that is the currency guard's business, not this test's.
    e["MLV_ALLOW_STALE_TOOLS"] = "1"
    e.pop("MLV_ALLOW_STALE_MASTER_REF", None)
    if extra_env:
        e.update(extra_env)
    return subprocess.run(
        ["pwsh", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
         "-File", str(DERIVE), "-RepoRoot", str(clone), "-QueueFile", str(queue),
         "-MasterRef", ref, "-NoLandingProbe"],
        text=True, capture_output=True, env=e,
    )


def test_queue_derive_REFUSES_a_master_ref_that_is_behind_its_upstream(tmp_path):
    clone, queue = stale_ref_repo(tmp_path)
    r = run_derive(clone, queue, "main")
    assert r.returncode == 14, "expected refusal exit 14, got %d: %s%s" % (
        r.returncode, r.stdout, r.stderr)
    assert "STALE MEASURING REF REFUSED" in r.stderr
    assert "2 commit(s) behind" in r.stderr, r.stderr
    # The refusal must be ACTIONABLE, not merely correct: it names the fix and the escape hatch.
    assert "git -C" in r.stderr and "fetch" in r.stderr
    assert "MLV_ALLOW_STALE_MASTER_REF=1" in r.stderr


def test_the_stale_ref_refusal_has_a_working_escape_hatch(tmp_path):
    clone, queue = stale_ref_repo(tmp_path)
    r = run_derive(clone, queue, "main", {"MLV_ALLOW_STALE_MASTER_REF": "1"})
    assert r.returncode == 0, "escape hatch did not let the audit run: %s%s" % (r.stdout, r.stderr)
    assert "NO MISMATCHES" in r.stdout


def test_measuring_against_the_upstream_directly_is_never_refused(tmp_path):
    """The refusal must not fire on the one ref that is current by definition."""
    clone, queue = stale_ref_repo(tmp_path)
    r = run_derive(clone, queue, "origin/main")
    assert r.returncode == 0, "%s%s" % (r.stdout, r.stderr)


def test_a_branch_that_is_AHEAD_of_its_upstream_is_not_refused(tmp_path):
    """Unpushed local work is normal development, NOT the staleness defect. Refusing on it would
    make the tool unusable exactly when someone is building a change to the board."""
    clone, queue = stale_ref_repo(tmp_path)
    subprocess.run(["git", "merge", "-q", "origin/main"], cwd=clone, check=True)
    (clone / "f.txt").write_text("local")
    subprocess.run(["git", "commit", "-qam", "unpushed"], cwd=clone, check=True)
    r = run_derive(clone, queue, "main")
    assert r.returncode == 0, "a branch AHEAD of its upstream was refused: %s%s" % (
        r.stdout, r.stderr)


def test_the_stale_ref_guard_fails_OPEN_when_there_is_no_upstream(tmp_path):
    """Polarity copied from assert-script-currency.ps1: stop only on PROVEN drift. A repo with no
    remote cannot prove anything, and a guard that blocked on 'I could not check' would be worse
    than the bug it prevents."""
    repo = tmp_path / "solo"
    repo.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "main"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.email", "t@e.com"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.name", "T"], cwd=repo, check=True)
    (repo / "f.txt").write_text("x")
    subprocess.run(["git", "add", "-A"], cwd=repo, check=True)
    subprocess.run(["git", "commit", "-qm", "x"], cwd=repo, check=True)
    queue = tmp_path / "q.json"
    queue.write_text(json.dumps({"schema": "dual-lane-queue.v1", "items": []}))
    r = run_derive(repo, queue, "main")
    assert r.returncode == 0, "guard blocked a repo with no upstream to compare: %s" % r.stderr
    assert "STALE MEASURING REF" not in r.stderr


def test_the_refusal_suggests_a_fix_that_actually_WORKS_when_the_ref_is_checked_out(tmp_path):
    """MEASURED while using this guard on 2026-09-05, minutes after writing it.

    It printed `git fetch fork master:master`. Git REFUSES that with "refusing to fetch into
    branch 'refs/heads/master' checked out at ..." -- and the board root had moved onto master
    hours earlier, so the single command the tool suggested was the one command that could not
    work. A refusal that names an impossible fix is a refusal nobody can act on, which is most of
    the way back to being silent.
    """
    clone, queue = stale_ref_repo(tmp_path)   # 'main' IS checked out in this clone
    r = run_derive(clone, queue, "main")
    assert r.returncode == 14
    assert "merge --ff-only origin/main" in r.stderr, r.stderr
    assert "is CHECKED OUT at that path" in r.stderr, r.stderr
    # The impossible form must not be OFFERED AS A COMMAND. It may still be NAMED in the prose
    # that explains why it is not offered -- an earlier draft of this test failed on exactly that
    # sentence, which is the test being wrong rather than the message.
    commands = [l for l in r.stderr.splitlines() if l.strip().startswith("git -C")]
    assert commands, "the refusal offered no command at all"
    assert not [l for l in commands if "main:main" in l], (
        "still OFFERING the refspec fetch that git refuses for a checked-out branch: %s" % commands
    )


def test_the_refusal_suggests_the_refspec_fetch_when_the_ref_is_NOT_checked_out(tmp_path):
    """The other half of the same decision. With the ref not checked out anywhere, the one-line
    refspec fetch is correct and is the better advice -- it does not touch any working tree."""
    clone, queue = stale_ref_repo(tmp_path)
    head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=clone, text=True,
                          capture_output=True, check=True).stdout.strip()
    subprocess.run(["git", "checkout", "-q", "--detach", head], cwd=clone, check=True)
    r = run_derive(clone, queue, "main")
    assert r.returncode == 14
    assert "fetch origin main:main" in r.stderr, r.stderr
    assert "is CHECKED OUT at that path" not in r.stderr, r.stderr


# --- Invoke-Lane: a PROVIDER REFUSAL is a third outcome, never a completed run ----------
# Incident 2026-09-07T01:28Z (fleet-runs\20260907T012821Z): sol was dispatched for round 3 of
# the PR #79 review and codex refused it in 7.7 s with "You've hit your usage limit ... try
# again at Sep 10th". The receipt said exitCode=1, failure=null, complete=true, state=complete.
# Nothing downstream could tell "refused before any work" from "reviewed and objected", and the
# hub idled for an hour on what was actually an owner-side account rotation.
#
# Round 1 BLOCKER: codex echoes the prompt into stderr, and a text scan over the WHOLE
# transcript misclassified a review that merely quoted the incident. Round 2: BLOCKER x2 --
# (1) a completed review that READS this repo prints "api_error_status 429" into stderr via
# tool output and was classified refused even though it answered; (2) removing the echoed
# prompt line-by-line hid a genuine refusal identical to an echoed line. The fix (see
# lane-provider-refusal.ps1) is structural, never a phrase scan: codex is refused iff stdout
# is EMPTY and, after removing the echoed prompt as ONE BLOCK, a framed `ERROR:` line remains;
# claude is decided by its own JSON envelope fields (is_error / api_error_status), never text.

REFUSAL_HELPER = ROOT / "tools" / "coordination" / "lane-provider-refusal.ps1"

REAL_CODEX_USAGE_LIMIT_STDERR = (
    "2026-09-07T01:28:22.710128Z ERROR codex_models_manager::manager: failed to load models cache\n"
    "OpenAI Codex v0.147.0\n--------\nworkdir: C:\\!Layi Wkspc\\MLV-App\nmodel: gpt-5.6-sol\n"
    "--------\nuser\n# CROSS-FAMILY REVIEW: PR #79 at head 22483b33\n...\n"
    "ERROR: You've hit your usage limit. Visit https://chatgpt.com/codex/settings/usage to "
    "purchase more credits or try again at Sep 10th, 2026 8:09 PM.\n"
    "ERROR: You've hit your usage limit. Visit https://chatgpt.com/codex/settings/usage to "
    "purchase more credits or try again at Sep 10th, 2026 8:09 PM.\n"
)

REAL_CODEX_KNOWN_GOOD_STDERR = (
    "OpenAI Codex v0.147.0\n--------\nworkdir: C:\\!Layi Wkspc\\MLV-App\nmodel: gpt-5.6-sol\n"
    "provider: openai\napproval: never\nsandbox: read-only\nreasoning effort: high\n--------\n"
    "user\nReply with exactly: PROBE-OK\ncodex\nPROBE-OK\ntokens used\n22,014\nPROBE-OK\n"
)

# Measured 2026-09-05 on the claude engine, two dispatches of twelve (see Invoke-Lane's exit
# code comment): the JSON envelope carried this and exitCode 1.
REAL_CLAUDE_429_ENVELOPE = (
    '{"type":"result","subtype":"error","is_error":true,"api_error_status":429,'
    '"result":"You\'ve hit your session limit. Try again in 3 hours.","num_turns":0}\n'
)

CLAUDE_SUCCESS_QUOTING_ENVELOPE = (
    '{"type":"result","subtype":"success","is_error":false,'
    '"result":"ERROR: You\'ve hit your usage limit and api_error_status 429 in the quoted text",'
    '"num_turns":3}\n'
)

# Measured 2026-09-15, fleet-runs\ws-PLAY-COUNTERS-CPU-B-20260915T080318Z: the lane CLI's OAuth token
# expired after an account rotation. exit 1 in 5.9 s, USD 0, and no api_error_status - yet the
# receipt carried providerRefusal=null, so a dead login read as an ordinary incomplete run.
REAL_CLAUDE_OAUTH_EXPIRED_ENVELOPE = (
    '{"type":"result","subtype":"success","is_error":true,"api_error_status":null,'
    '"result":"Failed to authenticate: OAuth session expired and could not be refreshed",'
    '"terminal_reason":"api_error","num_turns":1}\n'
)


def test_an_expired_claude_oauth_session_is_a_provider_auth_refusal(tmp_path):
    r = _classify(tmp_path, "", "claude", answer=REAL_CLAUDE_OAUTH_EXPIRED_ENVELOPE)
    assert r is not None and r["kind"] == "provider-auth", r
    assert "owner re-authenticates" in r["remedy"], r
    # Quoting the phrase in a SUCCESSFUL answer is still not a refusal.
    quoting = ('{"type":"result","subtype":"success","is_error":false,'
               '"result":"the log said Failed to authenticate: OAuth session expired","num_turns":2}\n')
    assert _classify(tmp_path, "", "claude", answer=quoting) is None
    # sol PR #117 BLOCKER repro: a status on a SUCCESSFUL envelope must not let quoted text classify.
    quoting_with_status = ('{"type":"result","subtype":"success","is_error":false,"api_error_status":401,'
                           '"result":"Failed to authenticate: OAuth session expired"}\n')
    assert _classify(tmp_path, "", "claude", answer=quoting_with_status) is None
    # ...while the numeric 429 status still classifies on its own.
    status_429 = '{"type":"result","subtype":"success","is_error":false,"api_error_status":429,"result":"ok"}\n'
    r429 = _classify(tmp_path, "", "claude", answer=status_429)
    assert r429 is not None and r429["kind"] == "provider-rate-limit", r429


def _classify(tmp_path, text, engine, prompt="", answer="", timed_out=False, provider_event="", output_incomplete=False):
    src = tmp_path / "lane-stderr.txt"
    src.write_text(text, encoding="utf-8")
    psrc = tmp_path / "lane-prompt.txt"
    psrc.write_text(prompt, encoding="utf-8")
    asrc = tmp_path / "lane-answer.txt"
    asrc.write_text(answer, encoding="utf-8")
    cmd = (
        f". '{REFUSAL_HELPER}'; "
        f"$t = [IO.File]::ReadAllText('{src}'); "
        f"$p = [IO.File]::ReadAllText('{psrc}'); "
        f"$a = [IO.File]::ReadAllText('{asrc}'); "
        f"$r = Get-ProviderRefusal -Text $t -Engine '{engine}' -Prompt $p -Answer $a"
        + (" -TimedOut" if timed_out else "")
        + (" -OutputIncomplete" if output_incomplete else "")
        + (f" -ProviderEventKind '{provider_event}'" if provider_event else "") + "; "
        "if ($null -eq $r) { 'NULL' } else { $r | ConvertTo-Json -Compress }"
    )
    out = subprocess.run(
        ["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd],
        text=True, capture_output=True,
    )
    assert out.returncode == 0, out.stderr
    line = out.stdout.strip().splitlines()[-1]
    return None if line == "NULL" else json.loads(line)


def test_provider_refusal_classifies_the_real_codex_usage_limit_stderr(tmp_path):
    r = _classify(tmp_path, REAL_CODEX_USAGE_LIMIT_STDERR, "codex", answer="")
    assert r is not None, "the 2026-09-07 refusal must not read as a completed run"
    assert r["kind"] == "provider-usage-limit"
    assert r["engine"] == "codex"
    assert r["retryAfter"] == "Sep 10th, 2026 8:09 PM"
    assert "usage limit" in r["match"]
    assert "rotates" in r["remedy"], "a usage limit is an owner-side rotation, and the receipt says so"


def test_provider_refusal_is_null_on_a_real_known_good_transcript(tmp_path):
    # The falsifier beside its subject: the probe that proved the rotated account worked.
    # It answered ("PROBE-OK" on stdout), so nothing in stderr is even inspected.
    assert _classify(tmp_path, REAL_CODEX_KNOWN_GOOD_STDERR, "codex", answer="PROBE-OK") is None


def test_provider_refusal_classifies_the_claude_429_session_limit(tmp_path):
    r = _classify(tmp_path, "", "claude", answer=REAL_CLAUDE_429_ENVELOPE)
    assert r is not None
    assert r["kind"] == "provider-usage-limit"
    assert r["retryAfter"] == "3 hours"


def test_provider_refusal_claude_success_envelope_quoting_the_phrase_is_null(tmp_path):
    # sol PR #80 R2 BLOCKER (1): a completed run that merely QUOTES the vocabulary -- in its own
    # result text, and with stderr full of the same phrase -- must not classify as refused. Only
    # the envelope's own is_error / api_error_status fields decide for claude; text is never
    # evidence.
    stderr_full_of_phrase = (
        "api_error_status 429\nYou've hit your usage limit\nERROR: You've hit your usage limit\n"
    ) * 3
    r = _classify(tmp_path, stderr_full_of_phrase, "claude", answer=CLAUDE_SUCCESS_QUOTING_ENVELOPE)
    assert r is None


def test_provider_refusal_claude_survives_diagnostic_noise_around_the_envelope(tmp_path):
    # sol PR #80 R3 MAJOR: whole-string ConvertFrom-Json fails OPEN -- the instant stdout carries
    # ANY non-whitespace diagnostic line before or after the envelope, the old code's single
    # try/catch swallowed a REAL refusal as null. Invoke-Lane harvests raw, unfiltered stdout, so
    # this is reachable whenever anything else writes to stdout alongside --output-format json.
    # sol's own repro, verbatim in shape: a "diagnostic" line before the envelope. The envelope
    # carries "type":"result" -- the real --output-format json shape (sol PR #80 R4 MAJOR below).
    envelope = (
        '{"type":"result","subtype":"error","is_error":true,"api_error_status":429,'
        '"result":"You\'ve hit your session limit"}'
    )
    r = _classify(tmp_path, "", "claude", answer="diagnostic\n" + envelope)
    assert r is not None, "a diagnostic line before the envelope must not hide a real refusal"
    assert r["kind"] == "provider-usage-limit"
    # Noise AFTER the envelope must not hide it either.
    r2 = _classify(tmp_path, "", "claude", answer=envelope + "\ntrailing diagnostic noise")
    assert r2 is not None
    assert r2["kind"] == "provider-usage-limit"


def test_provider_refusal_claude_requires_the_result_envelope_shape_not_any_json_line(tmp_path):
    # sol PR #80 R4 MAJOR (sol's own repro, verbatim in shape): the R3 fix trusted the FIRST
    # parseable JSON-object line, so a JSON-shaped diagnostic carrying its own is_error /
    # api_error_status fields -- printed BEFORE the real envelope -- was picked instead, producing
    # a FALSE refusal even though the run completed successfully. Only a line shaped like the real
    # --output-format json envelope (carries "type":"result") may be treated as the envelope.
    fake_diagnostic = (
        '{"is_error":true,"api_error_status":429,"result":"You have hit your usage limit"}'
    )
    real_envelope = (
        '{"type":"result","subtype":"success","is_error":false,'
        '"result":"ordinary completed answer","num_turns":2}'
    )
    r = _classify(tmp_path, "", "claude", answer=fake_diagnostic + "\n" + real_envelope)
    assert r is None, "a JSON-shaped diagnostic without type:result must never be mistaken for the envelope"
    # Mirror: a benign JSON diagnostic must not hide a later GENUINE refusal envelope either.
    benign_diagnostic = '{"note":"some other tool wrote this JSON line"}'
    real_refusal = (
        '{"type":"result","subtype":"error","is_error":true,"api_error_status":429,'
        '"result":"You\'ve hit your session limit"}'
    )
    r2 = _classify(tmp_path, "", "claude", answer=benign_diagnostic + "\n" + real_refusal)
    assert r2 is not None
    assert r2["kind"] == "provider-usage-limit"


# sol PR #80 round 1 BLOCKER (2026-09-07): codex echoes the prompt into stderr, and the first
# version scanned every line, so a review whose PROMPT quoted the incident classified itself as
# refused. sol PR #80 round 2 BLOCKER (finding 1): a completed review that READS this repo prints
# "api_error_status 429" into stderr via tool-output/citation lines and was classified refused
# even though it answered. Both repros are sol's own, verbatim in shape.
def test_provider_refusal_ignores_prose_that_merely_quotes_a_refusal(tmp_path):
    prompt = (
        "# CROSS-FAMILY REVIEW: PR #80\n"
        "The incident: ERROR: You've hit your usage limit. Visit ... try again at Sep 10th, 2026 8:09 PM.\n"
        "Verify it.\n"
    )
    answer = "Successful review quotes: You've hit your usage limit. Verdict APPROVE.\n"
    stderr = (
        prompt
        + "#   CITE-TXN-1 the receipt recorded api_error_status 429 \"You've hit your session limit\"\n"
        + "ERROR: this line is a reviewer quoting: You've hit your usage limit\n"
    )
    # It answered: the classifier never even reaches the text below, which is exactly why a
    # reviewer's citations and quotations cannot self-classify as a refusal.
    assert _classify(tmp_path, stderr, "codex", prompt=prompt, answer=answer) is None


def test_provider_refusal_ignores_the_echoed_prompt_but_still_sees_a_real_error_line(tmp_path):
    prompt = (
        "# CROSS-FAMILY REVIEW: PR #80\n"
        "The incident: ERROR: You've hit your usage limit. Visit ... try again at Sep 10th, 2026 8:09 PM.\n"
        "Verify it.\n"
    )
    # Echo only: the prompt's ERROR line appears in stderr because codex printed the prompt back.
    # No answer: a genuine refusal never produces stdout.
    echoed = "OpenAI Codex v0.147.0\n--------\nuser\n" + prompt + "codex\n"
    assert _classify(tmp_path, echoed, "codex", prompt=prompt, answer="") is None
    # Echo PLUS a genuine refusal line that is not in the prompt: still a refusal.
    refused = echoed + "ERROR: You've hit your usage limit. Visit x to purchase more credits or try again at Sep 11th, 2026 1:00 AM.\n"
    r = _classify(tmp_path, refused, "codex", prompt=prompt, answer="")
    assert r is not None and r["retryAfter"] == "Sep 11th, 2026 1:00 AM"


def test_provider_refusal_removes_the_echoed_prompt_as_one_block_not_line_by_line(tmp_path):
    # sol PR #80 R2 BLOCKER (finding 2): a genuine refusal line IDENTICAL to an echoed prompt
    # line must still be seen. Removing the prompt line-by-line would delete every occurrence,
    # including the provider's own, real, second one. Removing it as one verbatim block only
    # deletes the FIRST occurrence, leaving a later identical line intact.
    x = "ERROR: You've hit your usage limit. Visit x or try again at Sep 10th, 2026 8:09 PM.\n"
    prompt = x
    stderr_with_second_error = "user\n" + x + "\ncodex\n" + x + "\n"
    r = _classify(tmp_path, stderr_with_second_error, "codex", prompt=prompt, answer="")
    assert r is not None
    assert r["retryAfter"] == "Sep 10th, 2026 8:09 PM"
    # Only the echoed occurrence, once: nothing left after the block is removed.
    stderr_echo_only = "user\n" + x + "\n"
    assert _classify(tmp_path, stderr_echo_only, "codex", prompt=prompt, answer="") is None


def test_provider_refusal_requires_the_provider_frame_not_just_the_phrase(tmp_path):
    # Same words, no ERROR: frame -> not a refusal. With the frame -> refusal. Empty answer
    # required in both cases: a real answer means it ran.
    assert _classify(tmp_path, "you've hit your usage limit\n", "codex", answer="") is None
    assert _classify(tmp_path, "ERROR: you've hit your usage limit\n", "codex", answer="") is not None


def test_provider_refusal_requires_an_empty_answer_even_with_a_framed_line(tmp_path):
    # A non-empty answer means the lane ran and produced something: never a refusal, no matter
    # what the (irrelevant, historical) stderr says.
    assert _classify(tmp_path, "ERROR: you've hit your usage limit\n", "codex", answer="APPROVE") is None


def test_provider_refusal_treats_empty_output_as_no_refusal(tmp_path):
    # Silence is not a refusal; it is the -999/incomplete path, which the receipt already names.
    assert _classify(tmp_path, "", "codex", answer="") is None
    assert _classify(tmp_path, "", "claude", answer="") is None


def test_invoke_lane_records_a_provider_refusal_as_refused_not_complete():
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "lane-provider-refusal.ps1" in body, "Invoke-Lane must dot-source the one classifier"
    assert "Get-ProviderRefusal -Text $stderrText -Answer $refusalAnswer" in body, (
        "classification must read the harvested stderr and the harvested answer separately, "
        "never a blended blob (sol PR #80 R1+R2 BLOCKERs); K4 r2: the answer is the SAME selected answer "
        "the completion evidence uses (codex: last-message file else stdout), not stdout alone"
    )
    assert "-Prompt $Prompt" in body, "the echoed prompt must be excluded from classification (sol PR #80 R1 BLOCKER)"
    assert "providerRefusal = $providerRefusal" in body, "the receipt must carry the refusal verbatim"
    assert "elseif ($null -ne $providerRefusal) { 'refused' }" in body, "state must have a third value"
    assert "$null -eq $failure -and $null -eq $providerRefusal -and $processEnded -and $workEvidence.workCompleted -eq $true" in body, (
        "complete must be false on refusal, on failure, and without positive work evidence"
    )


# --- Invoke-Lane: `complete` is POSITIVE evidence the work finished, never "the process ended" ---
# Incident 2026-09-14, fleet-runs\ws-PLAY-COUNTERS-CPU-20260914T151951Z: exitCode 1 and this
# envelope (trimmed to the deciding fields), yet the receipt said state=complete, complete=true.
REAL_CLAUDE_MAX_TURNS_ENVELOPE = (
    '{"type":"result","subtype":"error_max_turns","is_error":true,"num_turns":66,'
    '"stop_reason":"tool_use","terminal_reason":"max_turns","total_cost_usd":4.87,'
    '"errors":["Reached maximum number of turns (65)"]}\n'
)
CLAUDE_SUCCESS_ENVELOPE = (
    '{"type":"result","subtype":"success","is_error":false,"num_turns":18,'
    '"stop_reason":"end_turn","terminal_reason":"completed","result":"done"}\n'
)
# Measured on this board: is_error=true while subtype still says success.
CLAUDE_API_ERROR_SUCCESS_SUBTYPE_ENVELOPE = (
    '{"type":"result","subtype":"success","is_error":true,"terminal_reason":"api_error","result":"x"}\n'
)


def _work_evidence(tmp_path, engine, answer, exit_code, prompt_chars=None, require_verdict=False):
    asrc = tmp_path / "lane-answer.txt"
    asrc.write_text(answer, encoding="utf-8")
    extra = (f" -PromptChars {prompt_chars}" if prompt_chars is not None else "") + (
        " -RequireVerdict" if require_verdict else "")
    cmd = (
        f". '{REFUSAL_HELPER}'; "
        f"$a = [IO.File]::ReadAllText('{asrc}'); "
        f"Get-LaneWorkEvidence -Engine '{engine}' -Answer $a -ExitCode {exit_code}{extra} | ConvertTo-Json -Compress"
    )
    out = subprocess.run(
        ["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd],
        text=True, capture_output=True,
    )
    assert out.returncode == 0, out.stderr
    return json.loads(out.stdout.strip().splitlines()[-1])


def test_work_evidence_falsifier_exit_1_max_turns_is_not_complete(tmp_path):
    r = _work_evidence(tmp_path, "claude", REAL_CLAUDE_MAX_TURNS_ENVELOPE, 1)
    assert r["workCompleted"] is False, r
    assert r["subtype"] == "error_max_turns" and r["terminalReason"] == "max_turns", r


def test_work_evidence_max_turns_is_not_complete_even_with_exit_0(tmp_path):
    # The envelope alone must defeat completion: exit code is necessary, never sufficient.
    r = _work_evidence(tmp_path, "claude", REAL_CLAUDE_MAX_TURNS_ENVELOPE, 0)
    assert r["workCompleted"] is False, r
    assert r["reason"] == "envelope-is-error", r


def test_work_evidence_requires_every_success_signal(tmp_path):
    assert _work_evidence(tmp_path, "claude", CLAUDE_SUCCESS_ENVELOPE, 0)["workCompleted"] is True
    assert _work_evidence(tmp_path, "claude", CLAUDE_API_ERROR_SUCCESS_SUBTYPE_ENVELOPE, 0)["workCompleted"] is False
    # One falsifier per remaining conjunct (degraded review PR #111, opus-002 major): each envelope
    # passes every other guard, so deleting exactly that guard turns this red.
    bad_subtype = '{"type":"result","subtype":"error_during_execution","is_error":false,"terminal_reason":"completed"}\n'
    r = _work_evidence(tmp_path, "claude", bad_subtype, 0)
    assert r["workCompleted"] is False and r["reason"] == "subtype-error_during_execution", r
    bad_terminal = '{"type":"result","subtype":"success","is_error":false,"terminal_reason":"max_turns"}\n'
    r = _work_evidence(tmp_path, "claude", bad_terminal, 0)
    assert r["workCompleted"] is False and r["reason"] == "terminal-reason-max_turns", r
    no_is_error = '{"type":"result","subtype":"success","terminal_reason":"completed"}\n'
    r = _work_evidence(tmp_path, "claude", no_is_error, 0)
    assert r["workCompleted"] is False and r["reason"] == "envelope-is-error-absent", r
    # terminal_reason absent on an otherwise-successful envelope is still completion.
    no_terminal = '{"type":"result","subtype":"success","is_error":false}\n'
    assert _work_evidence(tmp_path, "claude", no_terminal, 0)["workCompleted"] is True
    # No envelope on the claude engine is absence of evidence, not completion.
    assert _work_evidence(tmp_path, "claude", "", 0)["reason"] == "no-result-envelope"
    assert _work_evidence(tmp_path, "claude", "not json at all", 0)["workCompleted"] is False
    # codex exposes no envelope: exit 0 plus a real-sized answer is the observable, and non-zero defeats it.
    # (K4 r2: the control answer is a realistic length; a 6-char "answer" is under the codex answer floor.)
    assert _work_evidence(tmp_path, "codex", REAL_SIZED_CODEX_ANSWER, 0)["workCompleted"] is True
    assert _work_evidence(tmp_path, "codex", REAL_SIZED_CODEX_ANSWER, 1)["workCompleted"] is False


REAL_SIZED_CODEX_ANSWER = (
    "APPROVE. I read the diff in full, ran the read-only checks I could, and every invariant in the table holds "
    "on the literal inputs I traced; the one open point is recorded under self_failure."
)  # 170 characters, well above the 120-character codex answer floor


# KERNEL-K4-CODEX-SILENT-EXIT0-COMPLETED-1: a codex lane that exits 0 and answers nothing is not a
# finished lane. Kernel K4 needs POSITIVE completion evidence; "the process exited 0" is not it.
# Sampled 2026-11-06 (r2, every fleet-runs codex receipt with state=complete, exitCode=0 and a surviving
# answer file: 2380): with whitespace and Cf characters removed, the 7 answers under 120 chars are all
# smoke probes with prompts under 200 bytes; every prompt of 400+ bytes answered with >= 231 chars. So the
# 120-char floor (prompt 400+ chars) rejects 0 real answers; replaying the real helper over the sample
# rejects exactly 1, a key whose own answer says "verdict":null (a true positive).
def test_codex_exit_0_with_an_empty_answer_is_not_complete(tmp_path):
    r = _work_evidence(tmp_path, "codex", "", 0)
    assert r["workCompleted"] is False, r
    assert r["reason"] == "codex-empty-answer", r


def test_codex_exit_0_with_a_whitespace_only_answer_is_not_complete(tmp_path):
    for blank in ("   ", "\n", "\r\n\r\n", "\t \n  \t", "  \n"):
        r = _work_evidence(tmp_path, "codex", blank, 0)
        assert r["workCompleted"] is False, (blank, r)
        assert r["reason"] == "codex-empty-answer", (blank, r)


def test_codex_exit_0_with_a_real_answer_stays_complete(tmp_path):
    assert _work_evidence(tmp_path, "codex", REAL_SIZED_CODEX_ANSWER, 0)["workCompleted"] is True
    # Surrounding whitespace never hides a real answer; only an answer that is ALL whitespace is empty.
    assert _work_evidence(tmp_path, "codex", "\n\n  " + REAL_SIZED_CODEX_ANSWER + "  \n", 0)["workCompleted"] is True


def test_codex_nonzero_exit_keeps_its_exit_code_reason_over_the_empty_answer_reason(tmp_path):
    # The exit code is checked first so an existing receipt reader still sees exit-code-N.
    assert _work_evidence(tmp_path, "codex", "", 1)["reason"] == "exit-code-1"


def _codex_answer(tmp_path, last, stdout):
    # Feeds both inputs through files so quoting and newlines cannot change what is tested.
    lf, sf = tmp_path / "last.txt", tmp_path / "stdout.txt"
    lf.write_text(last, encoding="utf-8")
    sf.write_text(stdout, encoding="utf-8")
    cmd = (
        f". '{REFUSAL_HELPER}'; "
        f"$l = [IO.File]::ReadAllText('{lf}'); $s = [IO.File]::ReadAllText('{sf}'); "
        "Get-CodexLaneAnswer -LastMessage $l -Stdout $s | ConvertTo-Json -Compress"
    )
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd],
                         text=True, capture_output=True)
    assert out.returncode == 0, out.stderr
    return json.loads(out.stdout.strip().splitlines()[-1])


def test_codex_answer_for_evidence_is_the_last_message_file_when_stdout_is_empty(tmp_path):
    # Adversary A1 (b4372775): exit 0, stdout '', the real answer only in the -o last-message file.
    # Judging stdout alone called that real answer empty, i.e. a false 'not completed' on a real answer.
    ans = _codex_answer(tmp_path, REAL_SIZED_CODEX_ANSWER + "\n", "")
    assert ans.replace("\r\n", "\n").strip() == REAL_SIZED_CODEX_ANSWER, ans  # write_text writes CRLF on Windows
    assert _work_evidence(tmp_path, "codex", ans, 0)["workCompleted"] is True


def test_codex_answer_for_evidence_falls_back_to_stdout_and_never_to_stderr(tmp_path):
    assert _codex_answer(tmp_path, "  \n", "from stdout\n").strip() == "from stdout"
    # last file wins when both are real
    assert _codex_answer(tmp_path, "from file\n", "from stdout\n").strip() == "from file"
    # neither has an answer: '' (the helper has no stderr input at all), so the lane is not complete
    ans = _codex_answer(tmp_path, "", " \n")
    assert ans == "", ans
    assert _work_evidence(tmp_path, "codex", ans, 0)["reason"] == "codex-empty-answer"


def test_invoke_lane_judges_codex_completion_on_the_harvested_answer_not_on_stdout_alone():
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "$codexAnswerEvidence = Get-CodexLaneAnswer -LastMessage $lastMessage -Stdout $stdout" in body
    assert "-Answer $(if ($cfg.engine -eq 'codex') { $codexAnswerEvidence } else { $stdout }) -ExitCode $exitCode" in body, (
        "Get-LaneWorkEvidence must be fed the codex last-message answer; stdout alone mislabels a real answer as empty"
    )
    # The evidence answer is taken BEFORE the stderr narration fallback, never after it, and before the refusal call.
    assert body.index("$codexAnswerEvidence = Get-CodexLaneAnswer") < body.index("$final = $stderrText")
    assert body.index("$codexAnswerEvidence = Get-CodexLaneAnswer") < body.index("$providerRefusal = Get-ProviderRefusal")


def test_codex_unrelated_nonblank_answers_under_the_floor_are_not_complete(tmp_path):
    # sol r1 B1 / catalogue K4-01: the ledger (2026-11-01T17:10:49Z) names an "empty, whitespace-only or
    # unrelated answer". "Is this answer related" is not decidable, so the rule is evidence-bound: a length
    # floor on the answer with whitespace and Unicode Cf characters removed.
    for text in ("Sure, here is a poem about spring.", "Still working; please wait.", "{}"):
        r = _work_evidence(tmp_path, "codex", text, 0)
        assert r["workCompleted"] is False, (text, r)
        assert r["reason"] == "codex-answer-too-short", (text, r)


def test_codex_answer_of_only_zero_width_characters_is_empty_not_complete(tmp_path):
    # opus r1 note: .NET IsNullOrWhiteSpace does not treat U+200B (category Cf) as whitespace.
    for text in ("\u200b", "\u200b\u200b \n\ufeff", "\u2060\u200d"):
        r = _work_evidence(tmp_path, "codex", text, 0)
        assert r["workCompleted"] is False, (text, r)
        assert r["reason"] == "codex-empty-answer", (text, r)
    # Cf characters pad nothing: a short answer disguised with zero-width padding is still too short.
    r = _work_evidence(tmp_path, "codex", "\u200b" * 500 + "ok", 0)
    assert r["workCompleted"] is False and r["reason"] == "codex-answer-too-short", r


def test_codex_answer_floor_boundary_and_probe_exemption(tmp_path):
    at_floor = "x" * 120
    assert _work_evidence(tmp_path, "codex", at_floor, 0)["workCompleted"] is True
    assert _work_evidence(tmp_path, "codex", "x" * 119, 0)["reason"] == "codex-answer-too-short"
    # whitespace between words never counts toward the floor
    assert _work_evidence(tmp_path, "codex", " ".join(["x"] * 119), 0)["reason"] == "codex-answer-too-short"
    # A short probe prompt ("Reply with exactly: OK") legitimately gets a short answer.
    assert _work_evidence(tmp_path, "codex", "OK", 0, prompt_chars=22)["workCompleted"] is True
    # ... but a real task prompt does not, and an empty answer is empty for any prompt.
    assert _work_evidence(tmp_path, "codex", "OK", 0, prompt_chars=19000)["reason"] == "codex-answer-too-short"
    assert _work_evidence(tmp_path, "codex", "", 0, prompt_chars=22)["reason"] == "codex-empty-answer"
    # Unknown prompt size (the helper called without it) applies the floor.
    assert _work_evidence(tmp_path, "codex", "OK", 0)["reason"] == "codex-answer-too-short"


KEY_FINAL_JSON = ('{"verdict":"APPROVE","reviewer":"sol","subject_sha":"' + "a" * 40 + '","pr":771,"findings":[]}')
KEY_ANSWER_BODY = REAL_SIZED_CODEX_ANSWER + "\n\n"


def test_codex_key_answer_needs_a_final_json_object_with_a_verdict(tmp_path):
    ok = KEY_ANSWER_BODY + "```json\n" + KEY_FINAL_JSON + "\n```\n"
    assert _work_evidence(tmp_path, "codex", ok, 0, require_verdict=True)["workCompleted"] is True
    # long prose with no final json: a key that gave no verdict
    r = _work_evidence(tmp_path, "codex", KEY_ANSWER_BODY * 3, 0, require_verdict=True)
    assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", r
    # the FINAL json decides: an earlier provisional block with a verdict does not rescue a final one without
    prov = "```json\n" + KEY_FINAL_JSON + "\n```\n" + KEY_ANSWER_BODY + "```json\n{\"findings\":[]}\n```\n"
    r = _work_evidence(tmp_path, "codex", prov, 0, require_verdict=True)
    assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", r
    # an empty verdict string is not a verdict
    r = _work_evidence(tmp_path, "codex", KEY_ANSWER_BODY + "```json\n{\"verdict\":\"\"}\n```\n", 0, require_verdict=True)
    assert r["reason"] == "codex-no-verdict", r
    # unfenced trailing json object also counts
    assert _work_evidence(tmp_path, "codex", KEY_ANSWER_BODY + KEY_FINAL_JSON + "\n", 0, require_verdict=True)["workCompleted"] is True
    # without the switch (a non-key lane) no verdict is demanded
    assert _work_evidence(tmp_path, "codex", KEY_ANSWER_BODY * 3, 0)["workCompleted"] is True


def _prompt_demands_verdict(tmp_path, prompt):
    psrc = tmp_path / "pd-prompt.txt"
    psrc.write_text(prompt, encoding="utf-8")
    cmd = f". '{REFUSAL_HELPER}'; $p = [IO.File]::ReadAllText('{psrc}'); [string](Test-PromptDemandsVerdict -Prompt $p)"
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd],
                         text=True, capture_output=True)
    assert out.returncode == 0, out.stderr
    return out.stdout.strip().splitlines()[-1] == "True"


def test_prompt_demanding_a_verdict_json_is_the_key_signal(tmp_path):
    assert _prompt_demands_verdict(tmp_path, 'Final json:\n{"verdict":"APPROVE|CHANGES_REQUESTED","reviewer":"sol"}')
    assert _prompt_demands_verdict(tmp_path, '{ "verdict" : "CLEAN|FINDINGS" }')
    assert not _prompt_demands_verdict(tmp_path, "Reply with exactly: OK")
    assert not _prompt_demands_verdict(tmp_path, "Summarise the verdict of the committee.")


def test_r6_adv2_a1_a_field_fragment_without_an_object_is_not_a_verdict_demand(tmp_path):
    # adversary r6 pass 2 A1: the bare '"verdict"\s*:' pattern made a literal-output probe that merely quotes the field
    # ('Reply with exactly these 10 characters: "verdict":') demand a verdict, so its answer '"verdict":' was rejected.
    # A prompt demands a verdict by spelling a JSON OBJECT that carries the key: an opening brace comes before it.
    assert not _prompt_demands_verdict(tmp_path, 'Reply with exactly these 10 characters: "verdict":')
    assert not _prompt_demands_verdict(tmp_path, 'Print the key "verdict": then stop.')
    assert _prompt_demands_verdict(tmp_path, 'Final json:\n{\n  "head": {"sha": "abc"},\n  "verdict": "APPROVE"\n}')
    assert _prompt_demands_verdict(tmp_path, 'Reply with exactly: {"verdict":"APPROVE"}')


# The Invoke-Lane wiring is EXECUTED, not string-matched: the statements between the K4 sentinels run
# against fixture variables, so a later reassignment of $codexAnswerEvidence inside them reds.
def _sentinel_block(body, name):
    m = re.search(rf"# {name}-BEGIN\r?\n(.*?)# {name}-END", body, re.S)
    assert m, f"Invoke-Lane.ps1 lost its {name} sentinels"
    return m.group(1)


def _receipt_outcome_statements(body):
    # r8 (sol r7 B1): the REAL completion path past the evidence -- Invoke-Lane's own $workCompleted, receipt `state`
    # and `$propagated` exit statements, extracted verbatim (no failure, the process ended), so a refusal that outranks
    # workEvidence.workCompleted is seen as state=refused / exit 125 exactly as the runner writes it.
    wc = re.search(r"^\$workCompleted = \(\$null -eq \$failure.*$", body, re.M)
    st = re.search(r"\bstate\s+= (if \(\$null -ne \$failure\).*?else \{ 'incomplete' \})", body, re.S)
    pr = re.search(r"(\$propagated = switch \(\$exitCode\) \{.*?\r?\n\})\r?\nexit \$propagated", body, re.S)
    assert wc and st and pr, "Invoke-Lane.ps1 lost its $workCompleted / receipt state / $propagated statements"
    # NARROWED-1 r3 (r2 A3, pass on e1ec1c42 A1): $failure is no longer reset here; the harness sets it to $null before
    # the K4 block as Invoke-Lane does, and a row's `post_lookup` may decide a runner failure after the lookup.
    return ("$processEnded = ($exitCode -ne -999)\n" + wc.group(0) + "\n"
            + "$receiptState = " + st.group(1) + "\n" + pr.group(1) + "\n")


def _run_invoke_lane_codex_wiring(tmp_path, last, stdout, stderr, prompt, exit_code=0, engine="codex", receipt=False,
                                  timed_out=False, rollout=None, rollout_mtime_offset_s=None, pre_lookup="",
                                  post_lookup="", output_drain_timed_out=False):
    # r2 (PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1 adversary A1): the codex sessions root is ALWAYS a private tmp dir, so a
    # wiring row never reads this host's real ~/.codex/sessions; `rollout` = (session id, jsonl text) writes one rollout
    # into today's local day folder, the shape codex writes.
    sessions = tmp_path / "codex-sessions"
    if sessions.exists():
        shutil.rmtree(sessions)  # a previous call in the same tmp_path must not leave a rollout behind
    sessions.mkdir()
    if rollout is not None:
        sid, text = rollout
        day = sessions / datetime.now().strftime("%Y") / datetime.now().strftime("%m") / datetime.now().strftime("%d")
        day.mkdir(parents=True)
        rf = day / f"rollout-{datetime.now().strftime('%Y-%m-%dT%H-%M-%S')}-{sid}.jsonl"
        rf.write_bytes(text if isinstance(text, bytes) else text.encode("utf-8"))
        if rollout_mtime_offset_s is not None:  # a wall clock stepped back: the file's mtime lands before the run's start
            t = datetime.now().timestamp() + rollout_mtime_offset_s
            os.utime(rf, (t, t))
    body = LANE_RUNNER.read_text(encoding="utf-8")
    block_a, block_b = _sentinel_block(body, "K4-ANSWER"), _sentinel_block(body, "K4-EVIDENCE")
    block_c = _receipt_outcome_statements(body) if receipt else ""
    # NARROWED-1 r3: the finally's statement that voids a provider-event refusal once the runner's own outcome is decided
    block_v = _sentinel_block(body, "NARROWED-1-OUTCOME-OUTRANKS-EVENT") if receipt else ""
    out_obj = ("[pscustomobject]@{ refusal = $providerRefusal; evidence = $workEvidence; eventKind = $providerEventKind"
               + ("; state = $receiptState; complete = $workCompleted; exit = $propagated" if receipt else "")
               + " } | ConvertTo-Json -Compress -Depth 6\n")
    lf = tmp_path / "w.last.txt"
    if last is not None:
        lf.write_text(last, encoding="utf-8", newline="")
    elif lf.exists():
        lf.unlink()  # a previous call in the same tmp_path must not leave an answer behind
    (tmp_path / "w.stdout.txt").write_text(stdout, encoding="utf-8", newline="")
    (tmp_path / "w.stderr.txt").write_text(stderr, encoding="utf-8", newline="")
    (tmp_path / "w.prompt.txt").write_text(prompt, encoding="utf-8", newline="")
    (tmp_path / "block-a.ps1").write_text(block_a, encoding="utf-8")
    (tmp_path / "block-b.ps1").write_text(block_b, encoding="utf-8")
    (tmp_path / "block-c.ps1").write_text(block_c, encoding="utf-8")
    (tmp_path / "block-v.ps1").write_text(block_v, encoding="utf-8")
    (tmp_path / "pre-lookup.ps1").write_text(pre_lookup, encoding="utf-8")
    (tmp_path / "post-lookup.ps1").write_text(post_lookup, encoding="utf-8")
    script = (
        "Set-StrictMode -Version Latest; $ErrorActionPreference = 'Stop'\n"
        f". '{REFUSAL_HELPER}'\n"
        f"$cfg = @{{ engine = '{engine}' }}\n"
        f"$lastPath = '{lf}'\n"
        f"$stdout = [IO.File]::ReadAllText('{tmp_path / 'w.stdout.txt'}')\n"
        f"$stderrText = [IO.File]::ReadAllText('{tmp_path / 'w.stderr.txt'}')\n"
        f"$Prompt = [IO.File]::ReadAllText('{tmp_path / 'w.prompt.txt'}')\n"
        f"$exitCode = {exit_code}\n"
        f"$timedOut = {'$true' if timed_out else '$false'}\n"
        # Invoke-Lane sets $failure = $null long before the K4 block (NARROWED-1 r2 pass on c998a5d6 A6 reads it there)
        "$failure = $null\n"
        # Invoke-Lane sets $imageHoldRelease = $null before the try; a held image's release outcome is set before the K4 block
        "$imageHoldRelease = $null\n"
        # Invoke-Lane sets $outputDrainTimedOut from the bounded drain long before the K4 block (r6: an open drain is incomplete evidence)
        f"$outputEvidenceIncomplete = {'$true' if output_drain_timed_out else '$false'}\n"
        f"$env:MLV_CODEX_SESSIONS_DIR = '{sessions}'\n"
        "$startedUtc = (Get-Date).ToUniversalTime().AddMinutes(-1)\n"
        "$codexAnswerEvidence = ''\n"
        f". '{tmp_path / 'pre-lookup.ps1'}'\n"
        f". '{tmp_path / 'block-a.ps1'}'\n"
        f". '{tmp_path / 'block-b.ps1'}'\n"
        f". '{tmp_path / 'post-lookup.ps1'}'\n"
        f". '{tmp_path / 'block-v.ps1'}'\n"
        f". '{tmp_path / 'block-c.ps1'}'\n"
        + out_obj
    )
    (tmp_path / "wiring.ps1").write_text(script, encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(tmp_path / "wiring.ps1")],
                         text=True, capture_output=True)
    assert out.returncode == 0, out.stderr + out.stdout
    return json.loads(out.stdout.strip().splitlines()[-1])


def test_invoke_lane_wiring_valid_file_only_answer_with_recovered_error_narration_is_complete(tmp_path):
    # sol r1 B2 / catalogue K4-02: the last-message file holds the answer, stdout is empty, stderr narrates
    # an error the run recovered from. Refusal detection must judge the SAME answer the evidence uses.
    for narration in ("ERROR: upstream probe returned 429; recovered",
                      "ERROR: authentication failed on first attempt; recovered",
                      "ERROR: usage_limit_reached on first attempt; recovered"):
        w = _run_invoke_lane_codex_wiring(tmp_path, REAL_SIZED_CODEX_ANSWER, "", narration + "\n", "Review this change")
        assert w["refusal"] is None, (narration, w)
        assert w["evidence"]["workCompleted"] is True, (narration, w)


def test_invoke_lane_wiring_genuine_refusals_are_still_detected(tmp_path):
    # no answer anywhere + an ERROR-framed refusal line on stderr
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", "ERROR: you've hit your usage limit. try again at Nov 9th\n", "Review this change")
    assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-usage-limit", w
    assert w["evidence"]["workCompleted"] is False, w
    # A refusal that only reached the last-message file with a blank stdout and the ERROR line on stderr
    w = _run_invoke_lane_codex_wiring(tmp_path, "\u200b", "", "ERROR: authentication failed\n", "Review this change")
    assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-auth", w
    # a real answer that merely QUOTES refusal vocabulary is not a refusal
    w = _run_invoke_lane_codex_wiring(tmp_path, REAL_SIZED_CODEX_ANSWER + "\nERROR: you've hit your usage limit (quoted)\n", "", "", "Review this change")
    assert w["refusal"] is None, w


def test_invoke_lane_wiring_judges_the_selected_answer_for_completion_floor_and_verdict(tmp_path):
    key_prompt = 'Review.\nFinal json: {"verdict":"APPROVE|CHANGES_REQUESTED"}\n' + "x" * 600
    good = KEY_ANSWER_BODY + "```json\n" + KEY_FINAL_JSON + "\n```\n"
    # answer only in the last-message file
    w = _run_invoke_lane_codex_wiring(tmp_path, good, "", "", key_prompt)
    assert w["evidence"]["workCompleted"] is True, w
    # stdout alone, last-message file blank
    w = _run_invoke_lane_codex_wiring(tmp_path, " \n", good, "", key_prompt)
    assert w["evidence"]["workCompleted"] is True, w
    # a key prompt and a poem: too short; long prose with no verdict: no verdict
    w = _run_invoke_lane_codex_wiring(tmp_path, "Sure, here is a poem about spring.", "", "", key_prompt)
    assert w["evidence"]["reason"] == "codex-answer-too-short", w
    w = _run_invoke_lane_codex_wiring(tmp_path, KEY_ANSWER_BODY * 3, "", "", key_prompt)
    assert w["evidence"]["reason"] == "codex-no-verdict", w
    # the same prose answering a non-key prompt is complete
    w = _run_invoke_lane_codex_wiring(tmp_path, KEY_ANSWER_BODY * 3, "", "", "Summarise the layout of the repo. " + "x" * 600)
    assert w["evidence"]["workCompleted"] is True, w
    # a probe prompt gets a short answer
    w = _run_invoke_lane_codex_wiring(tmp_path, "OK", "", "", "Reply with exactly: OK")
    assert w["evidence"]["workCompleted"] is True, w
    # stderr narration alone is never an answer
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", "working... " * 40, "Reply with exactly: OK")
    assert w["evidence"]["reason"] == "codex-empty-answer", w


def test_codex_answer_of_supplementary_plane_format_characters_is_empty(tmp_path):
    # adversary A1: Unicode tag characters (U+E0061, category Cf) are surrogate pairs in UTF-16; a
    # code-unit regex leaves the halves behind and 60 of them read as 120 characters of substance.
    tags = "".join(chr(0xE0061) for _ in range(60))
    r = _work_evidence(tmp_path, "codex", tags, 0, prompt_chars=600)
    assert r["workCompleted"] is False and r["reason"] == "codex-empty-answer", r
    r = _work_evidence(tmp_path, "codex", tags + "ok", 0, prompt_chars=600)
    assert r["workCompleted"] is False and r["reason"] == "codex-answer-too-short", r
    # real supplementary-plane text still counts (an emoji is a character)
    assert _work_evidence(tmp_path, "codex", "\U0001F600" * 120, 0, prompt_chars=600)["workCompleted"] is True


def test_codex_final_fence_decides_even_when_it_is_malformed_or_not_an_object(tmp_path):
    # adversary A2: an earlier provisional block with a verdict must not rescue a broken final block.
    body = "x" * 120 + "\n```json\n" + '{"verdict":"APPROVE"}' + "\n```\n"
    for tail in ('```json\n{"verdict":null\n```', "```json\n[]\n```", '```json\n{"verdict":"APPROVE"', "```json\n```",
                 '```json\n[{"verdict":"APPROVE"}]\n```',                      # A1 (2nd pass): array, not object
                 '```json title="final"\n{"verdict":null}\n```',               # A2: info string after the language
                 '```json5\n{"verdict":null}\n```', '~~~json\n{"verdict":null}\n~~~'):
        r = _work_evidence(tmp_path, "codex", body + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (tail, r)
    # control: a well-formed final block after the provisional one is the verdict
    ok = body + '```json\n{"verdict":"CHANGES_REQUESTED"}\n```\n'
    assert _work_evidence(tmp_path, "codex", ok, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True


def test_invoke_lane_wiring_successful_answer_that_quotes_refusal_vocabulary_is_not_refused(tmp_path):
    # adversary A3: the prompt asked for the literal text; the run answered it. Base said not refused.
    for text in ("ERROR: authentication failed", "ERROR: you've hit your usage limit"):
        w = _run_invoke_lane_codex_wiring(tmp_path, text, text, "", "Reply with exactly: " + text)
        assert w["refusal"] is None, (text, w)
        assert w["evidence"]["workCompleted"] is True, (text, w)


def test_invoke_lane_wiring_zero_width_last_message_falls_back_to_stdout(tmp_path):
    # adversary A4: a last-message file holding only U+200B is blank, so stdout is the answer.
    w = _run_invoke_lane_codex_wiring(tmp_path, "\u200b", "x" * 120, "", "Review this change " + "p" * 400)
    assert w["evidence"]["workCompleted"] is True and w["refusal"] is None, w


def test_invoke_lane_wiring_final_json_without_properties_is_no_verdict_not_a_throw(tmp_path):
    # adversary A5 (strict mode): '{}' has no properties; reading .PSObject.Properties.Name threw.
    key_prompt = 'Review.\nFinal json: {"verdict":"APPROVE|CHANGES_REQUESTED"}\n' + "x" * 600
    w = _run_invoke_lane_codex_wiring(tmp_path, "x" * 120 + "\n{}", "", "", key_prompt)
    assert w["evidence"]["reason"] == "codex-no-verdict", w


def test_codex_verdict_field_name_is_case_exact(tmp_path):
    # adversary A3 (2nd pass): PowerShell member lookup is case-insensitive; the contract field is 'verdict'.
    for fld in ("VERDICT", "Verdict"):
        r = _work_evidence(tmp_path, "codex", "x" * 120 + "\n" + '{"%s":"APPROVE"}' % fld, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (fld, r)


def test_substance_length_honours_a_cap_below_one(tmp_path):
    # adversary A5 (2nd pass): Cap 0 returned 1 for a supplementary-plane character.
    cmd = (f". '{REFUSAL_HELPER}'; "
           "[string](Get-LaneAnswerSubstanceLength -Answer ([char]::ConvertFromUtf32(0x1F600) * 5) -Cap 0) + ' ' + "
           "[string](Get-LaneAnswerSubstanceLength -Answer ([char]::ConvertFromUtf32(0x1F600) * 5) -Cap 3)")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], text=True, capture_output=True)
    assert out.returncode == 0, out.stderr
    assert out.stdout.strip() == "1 3", out.stdout


def test_invoke_lane_wiring_refusal_text_delivered_as_the_answer_is_still_refused_when_stderr_corroborates(tmp_path):
    # adversary A6 (2nd pass): the base refused this (blank stdout, ERROR line on stderr). The same line in the
    # last-message file must not turn it into a completed lane. Without stderr corroboration (A3) it is an answer.
    e = "ERROR: you've hit your usage limit. try again at Nov 9th"
    prompt = "Review this change. " + "p" * 600
    w = _run_invoke_lane_codex_wiring(tmp_path, "\n".join([e, e, e]), "", e + "\n", prompt)
    assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-usage-limit", w
    w = _run_invoke_lane_codex_wiring(tmp_path, "\n".join([e, e, e]), "", "", prompt)
    assert w["refusal"] is None, w
    # one real line makes it an answer even with the ERROR line on stderr
    w = _run_invoke_lane_codex_wiring(tmp_path, REAL_SIZED_CODEX_ANSWER + "\n" + e, "", e + "\n", prompt)
    assert w["refusal"] is None, w


def test_codex_terminal_verdict_is_selected_by_position_across_fenced_and_unfenced_forms(tmp_path):
    # r3 Dot item 1 (the carried P2): any fence made the parser ignore a later UNFENCED final object. The
    # terminal candidate is the LAST one by position, whichever form it takes.
    prose = "x" * 130 + "\n"
    diff = "```diff\n- old\n+ new\n```\n"
    prov = "```json\n" + KEY_FINAL_JSON + "\n```\n"

    def done(text):
        return _work_evidence(tmp_path, "codex", text, 0, prompt_chars=600, require_verdict=True)

    # prose + fenced diff + final unfenced APPROVE: accepted
    assert done(prose + diff + KEY_FINAL_JSON + "\n")["workCompleted"] is True
    # a multi-line unfenced final object with nested object lines is still one object
    nested = '{\n  "verdict": "APPROVE",\n  "findings": [\n    {"id": 1}\n  ]\n}\n'
    assert done(prose + diff + nested)["workCompleted"] is True
    # provisional fenced APPROVE + final unfenced {"verdict": null}: not completed
    r = done(prose + prov + '{"verdict": null}\n')
    assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", r
    # provisional fenced APPROVE + malformed trailing unfenced JSON: not completed
    for bad in ('{"verdict": "APPROVE"', '{"verdict": }', '{"verdict":"APPROVE"} trailing'):
        r = done(prose + prov + bad + "\n")
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (bad, r)
    # the mirror: an unfenced draft followed by a final fenced block, the FENCE decides
    r = done(prose + KEY_FINAL_JSON + "\n```json\n{\"verdict\":null}\n```\n")
    assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", r
    assert done(prose + '{"verdict":null}\n' + prov)["workCompleted"] is True
    # controls: closing prose with no object line after the final fenced block does not disturb it
    assert done(prose + prov + "Done.\n")["workCompleted"] is True


def test_codex_fence_closes_only_on_the_same_character_and_at_least_the_opening_length(tmp_path):
    # r3 Dot item 3: ``` closed only by ~~~ made a malformed (unterminated) block count as a valid final one.
    obj = '{"verdict":"APPROVE"}'
    prose = "x" * 130 + "\n"

    def done(text):
        return _work_evidence(tmp_path, "codex", text, 0, prompt_chars=600, require_verdict=True)

    for bad in ("```json\n" + obj + "\n~~~\n", "~~~json\n" + obj + "\n```\n",
                "````json\n" + obj + "\n```\n",          # a 3-char close never closes a 4-char open
                "~~~~json\n" + obj + "\n~~~\n"):
        r = done(prose + bad)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (bad, r)
    for good in ("```json\n" + obj + "\n```\n", "~~~json\n" + obj + "\n~~~\n",
                 "````json\n" + obj + "\n````\n", "````json\n" + obj + "\n`````  \n"):  # same/longer close
        assert done(prose + good)["workCompleted"] is True, good
    # a shorter fence line INSIDE a longer block is content, so a provisional block cannot be re-closed early
    inner = "````md\n```json\n" + obj + "\n```\n````\n"
    assert done(prose + inner)["workCompleted"] is False, "the object is example text inside an md block"


# KEY-PUBLISH-GLUED-FENCE-1 r1 (ledger QUEUED 2026-12-19T06:31:22Z): two codex keys ended with the closing fence GLUED to the last json line
# ('}```', nothing after it): #1127 luna r5 (review-pr1127-luna-r5-20261219T0548Z, an APPROVE) and #891 luna r4 (2026-11-23). Both were booked
# codex-no-verdict. The fixture is the #1127 key's luna-001.last.txt byte for byte (LF; receipt outputSha256 40ae4962...).
GLUED_FENCE_FIXTURE = ROOT / "tools" / "coordination" / "testdata" / "glued-fence-pr1127-luna-r5.last.txt"
GLUED_FENCE_FIXTURE_SHA256 = "40ae49626daf027814e6fd80ceded9767860fbc5479869319cd6158ba6e72e15"


def _psq(path):
    """A path for a PowerShell SINGLE-QUOTED literal: an embedded apostrophe is doubled (adversary r1 pass 2 A4). PowerShell also ends a
    single-quoted literal on U+2018, U+2019, U+201A and U+201B, so each of those is doubled the same way (adversary r2 dad77639 A2)."""
    s = str(path)
    for q in ("'", "‘", "’", "‚", "‛"):
        s = s.replace(q, q + q)
    return s


# KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r10 (sol r9): an unbounded wait on a stalled pwsh child held the hosted check until the 45 minute job
# limit. The three glued-fence harnesses share this bound. Slowest child measured on the lane host: 1.8 s; 180 s leaves room for a loaded one.
_PWSH_HARNESS_TIMEOUT_S = 180


def _run_pwsh_harness(harness, args, **kwargs):
    bound = _PWSH_HARNESS_TIMEOUT_S
    try:
        return subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", *args], capture_output=True, timeout=bound, **kwargs)
    except subprocess.TimeoutExpired:
        # subprocess.run has already killed and reaped the child
        pytest.fail(f"{harness}: the pwsh child did not exit within {bound} s and was killed", pytrace=False)


def _glued_fence_eval(tmp_path, answer):
    """(workCompleted, reason, final verdict or None) for a codex key answer, written as exact UTF-8 bytes (no newline translation)."""
    asrc = tmp_path / "gf-answer.txt"
    asrc.write_bytes(answer.encode("utf-8"))
    cmd = (
        f". '{_psq(REFUSAL_HELPER)}'; "
        f"$a = [Text.UTF8Encoding]::new($false).GetString([IO.File]::ReadAllBytes('{_psq(asrc)}')); "
        "$w = Get-LaneWorkEvidence -Engine 'codex' -Answer $a -ExitCode 0 -PromptChars 600 -RequireVerdict; "
        "$o = Get-LaneFinalJsonObject -Answer $a; "
        "$v = if ($null -ne $o -and $o.ContainsKey('verdict') -and $o['verdict'] -is [string]) { $o['verdict'] } else { $null }; "
        "[ordered]@{ workCompleted = $w.workCompleted; reason = $w.reason; verdict = $v; text = $a } | ConvertTo-Json -Compress -EscapeHandling EscapeNonAscii"
    )
    out = _run_pwsh_harness("_glued_fence_eval", ["-Command", cmd], text=True)
    assert out.returncode == 0, out.stderr
    r = json.loads(out.stdout.strip().splitlines()[-1])
    # the harness judges the EXACT text it was given: a leading U+FEFF is text here, not a BOM to strip (adversary 5562bd44 A4)
    assert r["text"] == answer, ("harness read back a different text", answer[:8], (r["text"] or "")[:8])
    return r["workCompleted"], r["reason"], r["verdict"]


def test_codex_key_closing_fence_glued_to_the_last_json_line_is_read_only_when_it_ends_the_answer(tmp_path):
    # exact raw bytes: .gitattributes pins this file to eol=lf, so a CRLF copy is a different file and must fail the pin (adversary A5, r1)
    raw = GLUED_FENCE_FIXTURE.read_bytes()
    assert hashlib.sha256(raw).hexdigest() == GLUED_FENCE_FIXTURE_SHA256, "fixture is not the #1127 luna r5 last.txt"
    fx = raw.decode("utf-8")
    assert fx.endswith("[]}```"), "the fixture must end with the glued fence and nothing after it"
    prose = "x" * 130 + "\n\n"
    a = '{"verdict":"APPROVE","reviewer":"luna","subject_sha":"' + "a" * 40 + '","pr":1127,"findings":[]}'
    c = '{"verdict":"CHANGES_REQUESTED","reviewer":"luna","subject_sha":"' + "a" * 40 + '","pr":1127,"findings":[{"severity":"blocker"}]}'
    nov = ("codex-no-verdict",)
    # (a) the lost APPROVE reads APPROVE and completes; CRLF and a trailing JSON-whitespace tail do not change that
    assert _glued_fence_eval(tmp_path, fx) == (True, None, "APPROVE")
    assert _glued_fence_eval(tmp_path, fx.replace("\n", "\r\n") + " \t\r\n\r\n") == (True, None, "APPROVE")
    # (b) anything but JSON whitespace after the glued fence keeps it refused: prose, U+00A0, words on the same line
    for tail in ("\nThanks for reading.\n", " ", " done"):
        w, why, _ = _glued_fence_eval(tmp_path, fx + tail)
        assert w is False and why in nov, (tail, why)
    # (c) json that does not parse whole, or carries no verdict, stays refused
    for body in (a + "}", a[:-1] + ",}", '{"reviewer":"luna"}'):
        w, why, _ = _glued_fence_eval(tmp_path, prose + "```json\n" + body + "```")
        assert w is False and why in nov, (body, why)
    # (d) two blocks, the FIRST glued: today's rule unchanged. A glued run is not a close, so the first block runs on to the second
    # block's own-line close; that body does not parse and NEITHER block wins (refused). Both glued: the first never closes; refused.
    w, why, v = _glued_fence_eval(tmp_path, prose + "```json\n" + a + "```\n\nMore prose.\n\n```json\n" + c + "\n```\n")
    assert (w, why, v) == (False, "codex-no-verdict", None)
    w, why, v = _glued_fence_eval(tmp_path, prose + "```json\n" + c + "```\n\nMore prose.\n\n```json\n" + a + "```")
    assert (w, why, v) == (False, "codex-no-verdict", None)
    # (e) a normal own-line closing fence is unchanged; two own-line blocks: the LAST decides
    assert _glued_fence_eval(tmp_path, fx[:-3] + "\n```\n") == (True, None, "APPROVE")
    assert _glued_fence_eval(tmp_path, prose + "```json\n" + a + "\n```\n\n```json\n" + c + "\n```\n") == (True, None, "CHANGES_REQUESTED")
    # (f) an own-line block then a FINAL glued block: the final block decides
    assert _glued_fence_eval(tmp_path, prose + "```json\n" + c + "\n```\n\nRevised.\n\n```json\n" + a + "```") == (True, None, "APPROVE")
    # (g) the glued run must be the opening character and at least the opening length
    assert _glued_fence_eval(tmp_path, prose + "````json\n" + a + "```")[1] in nov
    assert _glued_fence_eval(tmp_path, prose + "```json\n" + a + "~~~")[1] in nov
    assert _glued_fence_eval(tmp_path, prose + "````json\n" + a + "`````") == (True, None, "APPROVE")
    # r2/r3 (fable r1 B1): grammar G5 -- a TILDE final fence is never a verdict block, whatever its info string (the publisher refuses it too)
    assert _glued_fence_eval(tmp_path, prose + "~~~json\n" + a + "~~~") == (False, "codex-no-verdict", None)
    # (h) a glued fence in the MIDDLE of the answer (another fenced block after it) stays refused
    assert _glued_fence_eval(tmp_path, prose + "```json\n" + a + "```\n\nNotes:\n\n```text\nx\n```\n")[1] in nov


# KEY-PUBLISH-GLUED-FENCE-1 r2/r3 (keys luna B1, opus B1, fable B1 on r1: the receipt reader and hub-tools publish_review_leg.py did not share one
# fence grammar). ONE grammar G (G0-G7, see Get-LaneGluedFenceScan) lives in ONE table, byte-identical to the hub-tools copy
# test_publish_review_leg_p1.glued-fence-grammar.json that publish_review_leg.py glued_fence_scan is tested against (same sha256 pin there).
# Every case's (state, reason, verdict) is HAND-SET. Both readers answering the same table the same way IS the cross-reader parity row.
GLUED_FENCE_GRAMMAR = ROOT / "tools" / "coordination" / "testdata" / "glued-fence-grammar.json"
GLUED_FENCE_GRAMMAR_SHA256 = "8d93fba3428009140c60b9eef4794df510be9fd6d1124b5b65d43e460aaff550"  # r5: + rule R0 and the G7 body-digit-run clause; r9: + cases acc-digit-run-4300, ref-body-digit-run


def _glued_fence_scan_texts(tmp_path, texts, name="gf-table"):
    """For each text, written as exact UTF-8 bytes: [scan state, scan reason, scan verdict, final verdict, workCompleted, work reason, the text
    the harness judged]. The last field lets every caller prove the harness judged the exact text it was given (adversary 5562bd44 A4)."""
    d = tmp_path / name
    d.mkdir()
    for i, t in enumerate(texts):
        (d / ("%03d.txt" % i)).write_bytes(t.encode("utf-8"))
    cmd = (
        f". '{_psq(REFUSAL_HELPER)}'; "
        f"foreach ($f in (Get-ChildItem -LiteralPath '{_psq(d)}' -Filter '*.txt' | Sort-Object Name)) {{ "
        # a failed read ends the batch here: PowerShell would otherwise go on and judge this row on the previous row's $a
        "try { $a = [Text.UTF8Encoding]::new($false).GetString([IO.File]::ReadAllBytes($f.FullName)) } "
        "catch { [Console]::Error.WriteLine('glued-fence batch: cannot read ' + $f.Name + ': ' + $_.Exception.Message); exit 3 }; "
        "$s = Get-LaneGluedFenceScan -Answer $a; $sv = $null; "
        "if ($s.state -eq 'accept') { $o = ConvertFrom-LaneJsonObject -Text $s.body; if ($null -ne $o -and $o.ContainsKey('verdict') -and $o['verdict'] -is [string]) { $sv = $o['verdict'] } }; "
        "$w = Get-LaneWorkEvidence -Engine 'codex' -Answer $a -ExitCode 0 -PromptChars 600 -RequireVerdict; "
        "$fo = Get-LaneFinalJsonObject -Answer $a; "
        "$fv = if ($null -ne $fo -and $fo.ContainsKey('verdict') -and $fo['verdict'] -is [string]) { $fo['verdict'] } else { $null }; "
        "[Console]::Out.WriteLine($f.BaseName + [char]9 + (@($s.state, $s.reason, $sv, $fv, $w.workCompleted, $w.reason, $a) | ConvertTo-Json -Compress -EscapeHandling EscapeNonAscii)) }"
    )
    out = _run_pwsh_harness("_glued_fence_scan_texts", ["-Command", cmd], text=True, encoding="utf-8")
    assert out.returncode == 0, out.stderr
    got = {}
    for ln in out.stdout.splitlines():
        if "\t" in ln:
            k, v = ln.split("\t", 1)
            got[int(k)] = json.loads(v)
    assert sorted(got) == list(range(len(texts))), sorted(got)
    return [got[i] for i in range(len(texts))]


def test_codex_receipt_reader_glued_fence_grammar_matches_the_shared_table(tmp_path):
    # exact raw bytes: .gitattributes pins this file to eol=lf (an autocrlf checkout no longer rewrites it), so a CRLF copy must fail the pin (adversary A5, r1)
    raw = GLUED_FENCE_GRAMMAR.read_bytes()
    assert hashlib.sha256(raw).hexdigest() == GLUED_FENCE_GRAMMAR_SHA256, "the grammar table is not the pinned shared table"
    cases = json.loads(raw.decode("ascii"))["cases"]
    assert len(cases) >= 40
    got = _glued_fence_scan_texts(tmp_path, [c["text"] for c in cases])
    assert [g[6] for g in got] == [c["text"] for c in cases], "the harness judged a different text than the table holds"
    bad_scan = [c["id"] for i, c in enumerate(cases) if got[i][:3] != [c["state"], c["reason"], c["verdict"]]]
    assert not bad_scan, bad_scan
    # every text that ends glued: the final verdict is the accepted block's, else None, and a refuse books codex-no-verdict (a refuse is final)
    bad_final = [c["id"] for i, c in enumerate(cases) if c["state"] != "not_glued" and got[i][3] != c["verdict"]]
    assert not bad_final, bad_final
    # (a short table text can meet the answer floor first, codex-answer-too-short; either way the receipt is never complete)
    bad_refuse = [c["id"] for i, c in enumerate(cases) if c["state"] == "refuse" and not (got[i][4] is False and got[i][5] in ("codex-no-verdict", "codex-answer-too-short"))]
    assert not bad_refuse, bad_refuse
    ids = {c["id"]: i for i, c in enumerate(cases)}
    # the three r1 key blockers and the no-open-fence row: the receipt is never complete and no verdict stands in
    for k in ("ref-luna-outer-4backtick-text", "ref-opus-outer-tilde-unclosed", "ref-fable-tilde-glued-after-approve", "ref-no-open-fence-after-block"):
        assert got[ids[k]][3:6] == [None, False, "codex-no-verdict"], (k, got[ids[k]])


def test_glued_fence_harnesses_judge_the_exact_text_a_leading_u_feff_included(tmp_path):
    # adversary 5562bd44 A4: both harnesses read their input file with ReadAllText, which drops a leading EF BB BF, so a text that BEGINS with
    # U+FEFF was judged without it. U+FEFF before a fence opener is not a U+0020 indent, so G refuses it (fence-indent) and no verdict stands.
    obj = '{"verdict":"CHANGES_REQUESTED","notes":"' + "n" * 130 + '"}'
    literal = "﻿```json\n" + obj + "```"
    assert _glued_fence_eval(tmp_path, literal) == (False, "codex-no-verdict", None)
    row = _glued_fence_scan_texts(tmp_path, [literal], name="gf-a4")[0]
    assert row[:2] == ["refuse", "fence-indent"] and row[3:6] == [None, False, "codex-no-verdict"], row
    # generated texts, exact oracle: the text the harness judged IS the Python string written (code point for code point)
    import random
    rnd = random.Random(20261221)
    leads = ["", "﻿", "﻿﻿", " ", "﻿ ", " ﻿", " ", "﻿x" * 3 + "\n"]
    shapes = ["```json\n" + obj + "```", "```json\n" + obj + "\n```\n", "x" * 130 + "\n\n```json\n" + obj + "```", "plain prose " * 12]
    texts = [rnd.choice(leads) + rnd.choice(shapes) + rnd.choice(["", "\n", "﻿", " \t\r\n"]) for _ in range(60)]
    texts += [literal, "﻿", "﻿﻿", "﻿A", ""]
    got = _glued_fence_scan_texts(tmp_path, texts, name="gf-a4-gen")
    bad = [(i, texts[i][:6], g[6][:6] if g[6] else g[6]) for i, g in enumerate(got) if (g[6] or "") != texts[i]]
    assert not bad, bad[:4]
    # a text that begins U+FEFF and then a fence opener is refused fence-indent, whatever follows
    feff_fence = [g for t, g in zip(texts, got) if t.startswith("﻿```")]
    assert feff_fence and all(g[:2] == ["refuse", "fence-indent"] for g in feff_fence if g[0] != "not_glued"), feff_fence[:2]


def test_glued_fence_single_answer_harness_keeps_the_json_kind_of_the_verdict(tmp_path):
    # KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r8 (sol r7): _glued_fence_eval cast the verdict with [string], so {"verdict":true} read back as
    # "True" while the receipt refuses the Boolean. Oracle over every JSON kind: only a JSON string is a verdict, every other kind reads None.
    kinds = {type(None): None, bool: "Boolean", int: "Number", float: "Number", list: "Array", dict: "Object"}
    for value in ("APPROVE", True, False, None, 0, 7, 1.5, [], ["APPROVE"], {}, {"verdict": "APPROVE"}):
        answer = "```json\n" + json.dumps({"verdict": value, "notes": "n" * 130}) + "```"
        if isinstance(value, str):
            want = (True, None, value)
        elif value is None:
            want = (False, "codex-no-verdict", None)
        else:
            want = (False, "codex-verdict-wrong-kind-" + kinds[type(value)], None)
        assert _glued_fence_eval(tmp_path, answer) == want, value


# KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r7 (adversary 527e0d56 A3, introduced major): r2-r6 read the codex key file by rule R0 (UTF-8 only, one
# EF BB BF dropped), so a substantive key led by a UTF-16 BOM read as U+FFFD U+FFFD and NUL-split bytes with no substance: on a timeout the runner
# replaced the file with the stderr diagnostics, and a recovered stderr error line became a provider refusal (exit 125). The base Get-Content -Raw
# read, restored in r7, decodes the file by its BOM. These rows drive the REAL code of Invoke-Lane.ps1: the K4-ANSWER block and the codex branch of
# the answer selection (from `$final = $codexAnswerEvidence` to the LANE-MODEL-CURRENCY-1 round 2 comment), extracted from the file.
def _codex_bom_answer_rows(tmp_path, cases):
    body = LANE_RUNNER.read_text(encoding="utf-8").replace("\r\n", "\n")
    k4 = _sentinel_block(body, "K4-ANSWER")
    m = re.search(r"\n(    \$final = \$codexAnswerEvidence\n.*?)\n    # LANE-MODEL-CURRENCY-1 round 2 \(sol blocker 2\)", body, re.S)
    assert m, "Invoke-Lane.ps1's codex answer branch lost its anchors"
    helpers = "\n".join(re.search(rf"(?ms)^function {n}\b.*?^\}}", body).group(0) for n in ("Write-Utf8NoBom", "Get-Sha256"))
    d = tmp_path / "a3"
    d.mkdir()
    manifest = []
    for name, c in cases.items():
        (d / (name + ".last.txt")).write_bytes(c["key"])
        (d / (name + ".stderr.txt")).write_bytes(c["stderr"].encode("utf-8"))
        manifest.append({"name": name, "path": str(d / (name + ".last.txt")), "stderrPath": str(d / (name + ".stderr.txt")), "timedOut": c["timedOut"]})
    (tmp_path / "a3-manifest.json").write_text(json.dumps(manifest), encoding="ascii")
    (tmp_path / "a3-k4.ps1").write_text(k4, encoding="utf-8")
    (tmp_path / "a3-branch.ps1").write_text(m.group(1) + "\n", encoding="utf-8")
    script = (
        "Set-StrictMode -Version Latest; $ErrorActionPreference = 'Stop'\n"
        "[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)\n"
        f". '{_psq(REFUSAL_HELPER)}'\n"
        + helpers + "\n"
        f"foreach ($c in @([IO.File]::ReadAllText('{_psq(tmp_path / 'a3-manifest.json')}') | ConvertFrom-Json)) {{\n"
        "    $cfg = @{ engine = 'codex' }; $lastPath = [string]$c.path; $stdout = ''; $Prompt = 'Return the sample label.'; $timedOut = [bool]$c.timedOut\n"
        "    $stderrText = [IO.File]::ReadAllText([string]$c.stderrPath)\n"
        "    $exitCode = if ($timedOut) { -1 } else { 0 }\n"
        # the next two lines only let this same harness run on the r6 head 527e0d56 (the RED proof), whose branch reads these variables
        "    $codexAnswerEvidence = ''; $lastMessage = $null; $final = ''; $failure = $null; $outputFileBytes = $null\n"
        "    $script:LaneAnswerFileWriteError = $null; $script:LaneAnswerFileBytesUnknown = $false\n"
        f"    . '{_psq(tmp_path / 'a3-k4.ps1')}'\n"
        f"    . '{_psq(tmp_path / 'a3-branch.ps1')}'\n"
        "    $r = [ordered]@{ answer = [string]$codexAnswerEvidence; final = [string]$final; refused = ($null -ne $providerRefusal); after = [Convert]::ToHexString([IO.File]::ReadAllBytes($lastPath)) }\n"
        "    [Console]::Out.WriteLine([string]$c.name + [char]9 + (ConvertTo-Json -Compress -EscapeHandling EscapeNonAscii -InputObject $r))\n"
        "}\n"
    )
    (tmp_path / "a3.ps1").write_text(script, encoding="utf-8")
    out = _run_pwsh_harness("_codex_bom_answer_rows", ["-File", str(tmp_path / "a3.ps1")])
    assert out.returncode == 0, out.stderr.decode("utf-8", "replace")
    got = {}
    for ln in (x.rstrip("\r") for x in out.stdout.decode("utf-8").split("\n")):
        if "\t" in ln:
            k, v = ln.split("\t", 1)
            got[k] = json.loads(v)
    assert set(got) == set(cases), sorted(set(cases) - set(got))
    return got


def test_codex_receipt_keeps_a_bom_led_substantive_key_answer_on_timeout_and_never_reads_it_as_a_refusal(tmp_path):
    utf16 = b"\xff\xfe\x00\x01\x01\x01\x0a\x00"  # A3's literal input: UTF-16LE BOM + U+0100 U+0101 LF
    text16 = "Āā\n"
    text8 = "Sample label: " + "x" * 40 + "\n"
    cases = {
        "utf16-timeout": {"key": utf16, "timedOut": True, "stderr": "diagnostic\n"},  # A3 case 1
        "utf16-recovered-stderr": {"key": utf16, "timedOut": False, "stderr": "ERROR: upstream probe returned 429; recovered\n"},  # A3 case 2
        "utf8bom-timeout": {"key": b"\xef\xbb\xbf" + text8.encode("utf-8"), "timedOut": True, "stderr": "diagnostic\n"},
    }
    got = _codex_bom_answer_rows(tmp_path, cases)
    for name, want in (("utf16-timeout", text16), ("utf16-recovered-stderr", text16), ("utf8bom-timeout", text8)):
        r = got[name]
        assert r["answer"] == want, (name, "the BOM-decoded key text is the codex answer", r["answer"])
        assert r["final"] == want, (name, "a stderr diagnostic never replaces a substantive file-only answer", r["final"])
        assert r["refused"] is False, (name, "a recovered stderr error never overrides a real file-only answer")
        after = bytes.fromhex(r["after"])
        assert b"diagnostic" not in after, (name, "the key file is never replaced by the stderr diagnostics", after)
        assert after.decode("utf-16" if after[:2] == b"\xff\xfe" else "utf-8-sig") == want, (name, after)


# KEY-PUBLISH-GLUED-FENCE-TRACKED-PR-1 r10 (sol r9): the harness bound and the batch read, as tests.
def _glued_fence_harness_calls():
    return (
        ("_glued_fence_eval", lambda d: _glued_fence_eval(d, "x")),
        ("_glued_fence_scan_texts", lambda d: _glued_fence_scan_texts(d, ["x"])),
        ("_codex_bom_answer_rows", lambda d: _codex_bom_answer_rows(d, {"one": {"key": b"x", "timedOut": False, "stderr": ""}})),
    )


def test_glued_fence_harness_bound_holds_for_every_child_duration_on_both_sides(tmp_path, monkeypatch):
    # a fake child clock, no process and no sleep: a child that needs `duration` seconds either finishes under the wait it was given or times out
    class Finished(Exception):
        pass

    def fake_run(args, *, timeout=None, **kwargs):
        if timeout is None or duration <= timeout:
            raise Finished
        raise subprocess.TimeoutExpired(args, timeout)

    bound = globals().get("_PWSH_HARNESS_TIMEOUT_S", 180)
    assert 120 <= bound <= 540, "room for a loaded host, and five stalled tests still end inside the 45 minute job limit"
    monkeypatch.setattr(subprocess, "run", fake_run)
    durations = (0, 1.8, 119, bound - 0.001, bound, bound + 0.001, bound + 1, 45 * 60, float("inf"))
    for i, duration in enumerate(durations):
        for name, call in _glued_fence_harness_calls():
            d = tmp_path / f"{i}-{name}"
            d.mkdir()
            if duration <= bound:
                with pytest.raises(Finished):
                    call(d)
            else:
                with pytest.raises(pytest.fail.Exception, match=f"{name}: .* within {bound} s"):
                    call(d)


def test_glued_fence_harnesses_kill_a_stalled_pwsh_child_and_fail_by_name(tmp_path, monkeypatch):
    # real children: every harness dot-sources REFUSAL_HELPER, so a helper that sleeps far past a short bound is a stalled child
    stall = tmp_path / "stall.ps1"
    stall.write_text("Start-Sleep -Seconds 40\n", encoding="utf-8")
    started = []

    class Recorded(subprocess.Popen):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, **kwargs)
            started.append(self)

    module = sys.modules[__name__]
    monkeypatch.setattr(module, "REFUSAL_HELPER", stall)
    monkeypatch.setattr(module, "_PWSH_HARNESS_TIMEOUT_S", 5, raising=False)
    monkeypatch.setattr(subprocess, "Popen", Recorded)
    for name, call in _glued_fence_harness_calls():
        d = tmp_path / name
        d.mkdir()
        with pytest.raises(pytest.fail.Exception, match=f"{name}: .* within 5 s"):
            call(d)
    assert len(started) == 3 and all(p.poll() is not None for p in started), [p.poll() for p in started]


def test_glued_fence_batch_harness_ends_at_once_when_a_fixture_read_fails(tmp_path, monkeypatch):
    # the second fixture is removed after the listing and before its read. The two rows are identical, so judging the second row on the first
    # row's text would pass every check the callers make.
    text = "```json\n" + json.dumps({"verdict": "APPROVE", "notes": "n" * 130}) + "```"
    victim = tmp_path / "gf-table" / "001.txt"
    wrapper = tmp_path / "remove-next.ps1"
    wrapper.write_text(
        f". '{_psq(REFUSAL_HELPER)}'\n"
        "$script:realScan = ${function:Get-LaneGluedFenceScan}\n"
        "function Get-LaneGluedFenceScan { param([string]$Answer) "
        f"[IO.File]::Delete('{_psq(victim)}'); & $script:realScan -Answer $Answer }}\n",
        encoding="utf-8-sig",
    )
    monkeypatch.setattr(sys.modules[__name__], "REFUSAL_HELPER", wrapper)
    with pytest.raises(AssertionError, match="glued-fence batch: cannot read 001.txt"):
        _glued_fence_scan_texts(tmp_path, [text, text])


def test_invoke_lane_wiring_unrelated_recovered_stderr_never_overturns_an_error_framed_answer(tmp_path):
    # r3 sol B1 / Dot item 2: the prompt asked for the literal text `ERROR: ...`; the run answered it; stderr
    # narrates an unrelated error the run recovered from. The answer must stand. Both delivery shapes.
    narration = "ERROR: upstream probe returned 429; recovered\n"
    for text in ("ERROR: file not found", "ERROR: missing semicolon"):
        prompt = "Reply with exactly: " + text
        for last, stdout in ((text, ""), (None, text), (text, text)):
            w = _run_invoke_lane_codex_wiring(tmp_path, last, stdout, narration, prompt)
            assert w["refusal"] is None, (text, last, stdout, w)
            assert w["evidence"]["workCompleted"] is True, (text, last, stdout, w)
    # a refusal-vocabulary answer whose stderr names a DIFFERENT kind is still the requested text
    w = _run_invoke_lane_codex_wiring(tmp_path, "ERROR: authentication failed", "", narration, "Reply with exactly: ERROR: authentication failed")
    assert w["refusal"] is None, w
    # a mixed ERROR answer (one line is not refusal text) is not the refusal delivered as the answer
    e = "ERROR: you've hit your usage limit. try again at Nov 9th"
    w = _run_invoke_lane_codex_wiring(tmp_path, "ERROR: file not found\n" + e, "", e + "\n", "Reply with exactly the lines")
    assert w["refusal"] is None, w
    # controls: a genuine refusal is still refused (blank answer; and the answer IS the refusal with the same kind on stderr)
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", e + "\n", "Review this change")
    assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-usage-limit", w
    w = _run_invoke_lane_codex_wiring(tmp_path, e, "", e + "\n", "Review this change")
    assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-usage-limit", w


def test_get_provider_refusal_direct_unrelated_recovered_stderr_is_not_a_refusal(tmp_path):
    # the helper called directly (not through the Invoke-Lane statements), sol's exact input
    r = _classify(tmp_path, "ERROR: upstream probe returned 429; recovered\n", "codex",
                  prompt="Reply with exactly: ERROR: file not found", answer="ERROR: file not found")
    assert r is None, r
    r = _classify(tmp_path, "ERROR: upstream probe returned 429; recovered\n", "codex", answer="ERROR: missing semicolon")
    assert r is None, r


# --- r8 (sol r7 B1, HUB RULING 20261108T0009Z): the discriminator is REQUESTED OUTPUT, not vocabulary. A provider refusal
# message is never text the prompt itself contains, so an ERROR-framed refusal-vocabulary answer whose every line occurs
# verbatim in the prompt is the requested output, even when a recovered stderr line names the same kind.
R8_SOL_WITNESSES = (
    ("Reply with exactly: ERROR: rate limit handling added", "ERROR: rate limit handling added",
     "ERROR: upstream probe returned 429; recovered\n"),
    ("Reply with exactly: ERROR: authentication failed (example)", "ERROR: authentication failed (example)",
     "ERROR: authentication failed on first attempt; recovered\n"),
    ("Reply with exactly: ERROR: usage_limit_reached is a test fixture", "ERROR: usage_limit_reached is a test fixture",
     "ERROR: usage_limit_reached on first attempt; recovered\n"),
)


def _r8_deliveries(answer):
    # file-only, stdout-only, combined
    return ((answer, ""), (None, answer), (answer, answer))


def _assert_complete(w, ctx):
    assert w["refusal"] is None, (ctx, w)
    assert w["evidence"]["workCompleted"] is True, (ctx, w)
    assert w["state"] == "complete" and w["complete"] is True and w["exit"] == 0, (ctx, w)


@pytest.mark.parametrize("delivery", ["file-only", "stdout-only", "combined"])
@pytest.mark.parametrize("witness", [0, 1, 2], ids=["rate-limit", "auth", "usage-limit"])
def test_r8_sol_b1_requested_error_framed_answer_with_same_kind_recovered_stderr_is_complete(tmp_path, witness, delivery):
    # sol r7 B1: nine executed counterexamples (3 kinds x file-only / stdout-only / combined) were state=refused, exit 125.
    prompt, answer, stderr = R8_SOL_WITNESSES[witness]
    last, stdout = dict(zip(("file-only", "stdout-only", "combined"), _r8_deliveries(answer)))[delivery]
    w = _run_invoke_lane_codex_wiring(tmp_path, last, stdout, stderr, prompt, receipt=True)
    _assert_complete(w, (prompt, last, stdout))


def test_r8_dot_requested_http_429_answer_with_recovered_429_stderr_is_complete(tmp_path):
    # Dot witness (bus 7737321, request 6714734662): last-message exactly the requested text, empty stdout, exit 0.
    w = _run_invoke_lane_codex_wiring(tmp_path, "ERROR: HTTP 429", "", "ERROR: upstream probe returned 429; recovered\n",
                                      "Reply with exactly this text and nothing else: ERROR: HTTP 429", receipt=True)
    _assert_complete(w, "dot")


def test_r8_requested_output_lines_are_trimmed_by_the_one_unicode_blank_rule(tmp_path):
    # the line trim is the r7 blank rule (Unicode whitespace, Cf, Cc), so blank padding the prompt does not carry, and a
    # CRLF prompt, never turn the requested text into a refusal.
    stderr = "ERROR: upstream probe returned 429; recovered\n"
    for answer in ("ERROR: HTTP 429 ", "　ERROR: HTTP 429​", "ERROR: HTTP 429\r\n \r\nERROR: HTTP 429  "):
        w = _run_invoke_lane_codex_wiring(tmp_path, answer, "", stderr, "Reply with exactly:\r\nERROR: HTTP 429\r\n", receipt=True)
        _assert_complete(w, repr(answer))
    # the helper itself, directly
    assert _classify(tmp_path, stderr, "codex", prompt="Say: ERROR: HTTP 429", answer="ERROR: HTTP 429 ") is None


def test_r8_genuine_refusal_control_answer_not_in_the_prompt_is_still_refused_and_outranks_work_completed(tmp_path):
    # control (must hold on both heads): the answer IS refusal text the prompt never contained, and stderr names the same
    # kind. INV-11: the refusal outranks workEvidence.workCompleted -> refused, complete=false, exit 125.
    w = _run_invoke_lane_codex_wiring(tmp_path, "ERROR: HTTP 429", "", "ERROR: HTTP 429\n", "Review this change", receipt=True)
    assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-rate-limit", w
    assert w["evidence"]["workCompleted"] is True, w
    assert w["state"] == "refused" and w["complete"] is False and w["exit"] == 125, w
    kinds = ("provider-rate-limit", "provider-auth", "provider-usage-limit")
    for (_, answer, stderr), kind in zip(R8_SOL_WITNESSES, kinds):
        for last, stdout in _r8_deliveries(answer):
            w = _run_invoke_lane_codex_wiring(tmp_path, last, stdout, stderr, "Review this change", receipt=True)
            assert w["refusal"] is not None and w["refusal"]["kind"] == kind, (answer, last, stdout, w)
            assert w["state"] == "refused" and w["exit"] == 125, (answer, w)


def test_r8_a_partially_requested_or_case_different_answer_is_still_refused(tmp_path):
    # EVERY substantive line must occur in the prompt, ordinally: one unrequested refusal line, or a case variant, is not
    # requested output.
    stderr = "ERROR: HTTP 429\n"
    prompt = "Reply with exactly: ERROR: HTTP 429"
    for answer in ("ERROR: HTTP 429\nERROR: rate limited, try again in 20s", "ERROR: http 429", "ERROR: HTTP  429"):
        w = _run_invoke_lane_codex_wiring(tmp_path, answer, "", stderr, prompt, receipt=True)
        assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-rate-limit", (answer, w)
        assert w["state"] == "refused" and w["exit"] == 125, (answer, w)
    # an empty prompt contains nothing
    assert _classify(tmp_path, stderr, "codex", prompt="", answer="ERROR: HTTP 429")["kind"] == "provider-rate-limit"


# PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1: the OpenAI content filter refuses a codex run with an ERROR-framed line that no
# refusal kind knew, so PR #880's sol r1 key (fleet-runs\review-pr880-sol-r1-20261121T0825Z, exit 1, empty stdout) was
# booked ended-incomplete with providerRefusal=null and held its claim. Verbatim from sol-001.err.txt:4303 (and :4304,
# the same line twice), U+2019 in "you're"; the ASCII-apostrophe spelling is verbatim from
# review-pr880-luna-r2d-20261122T0756Z\luna-001.err.txt:3828 (tool output of a lane that READ the sol stderr and answered).
REAL_CODEX_CONTENT_FILTER_LINE = (
    "ERROR: This content was flagged for possible cybersecurity risk. If this seems wrong, try rephrasing your request. "
    "If you\u2019re doing authorized security work that requires more cyber permissive safeguards, apply for Daybreak "
    "access via https://platform.openai.com/settings/organization/status-and-access before retrying."
)
REAL_CODEX_CONTENT_FILTER_LINE_ASCII = REAL_CODEX_CONTENT_FILTER_LINE.replace("\u2019", "'")
REAL_CODEX_CONTENT_FILTER_STDERR = (
    "OpenAI Codex v0.168.0\n--------\nworkdir: C:\\mlvtmp\\lane-LJ92-PRED1-DECODER-ONLY-1-20261121\nmodel: gpt-6.2-sol\n"
    "provider: openai\napproval: never\nsandbox: read-only\nreasoning effort: high\nreasoning summaries: none\n"
    "session id: 01a1fd53-87c0-7263-acef-538460993546\n--------\nuser\nReview PR #880\n"
    "codex\n| Python hygiene modules | 137 tests OK |\n                     1\n                     1\n\n\n"
    + REAL_CODEX_CONTENT_FILTER_LINE + "\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n113,715\n"
)
REAL_CODEX_CONTENT_FILTER_SID = "01a1fd53-87c0-7263-acef-538460993546"
CONTENT_FILTER_REMEDY = ("stop: the provider declined this content; do not retry, reword or send it to another seat or provider; "
                         "park it until a hub ruling reopens it; no rotation implied")


# r2 (adversary A1, HUB RULING): the non-text signal. The codex session rollout of the refused run, shaped verbatim from
# ~\.codex\sessions\2026\11\21\rollout-2026-11-21T02-57-53-01a1fd53-87c0-7263-acef-538460993546.jsonl (line 1
# session_meta, line 103 a tool output, line 109 the terminal task_complete with codex_error_info "cyber_policy"); the
# APP-PLAY-SCAN refusal's rollout (2026\11\30\...01a22d27-...jsonl line 201) ends the same way.
def _content_filter_rollout(sid=REAL_CODEX_CONTENT_FILTER_SID, started=None, info="cyber_policy", tail=None):
    started = started or datetime.now(timezone.utc)
    ts = started.strftime("%Y-%m-%dT%H:%M:%S.") + f"{started.microsecond // 1000:03d}Z"
    meta = {"timestamp": ts, "ordinal": 0, "type": "session_meta", "payload": {"session_id": sid, "id": sid, "timestamp": ts}}
    tool = {"timestamp": ts, "ordinal": 103, "type": "response_item", "payload": {
        "type": "custom_tool_call_output", "call_id": "call_ffa6", "output": [{"type": "input_text", "text": "Output:\n"}]}}
    done = {"timestamp": ts, "ordinal": 108, "type": "event_msg", "payload": {
        "type": "task_complete", "turn_id": "01a1fd53-8aee", "last_agent_message": None,
        "error": {"message": REAL_CODEX_CONTENT_FILTER_LINE[len("ERROR: "):], "codex_error_info": info}}}
    rows = [meta, tool] + ([done] if tail is None else tail)
    return sid, "".join(json.dumps(r) + "\n" for r in rows)


def _refusal_kinds(tmp_path, line):
    src = tmp_path / "kinds-line.txt"
    src.write_text(line, encoding="utf-8")
    cmd = (f". '{REFUSAL_HELPER}'; $l = [IO.File]::ReadAllText('{src}'); "
           "ConvertTo-Json -Compress -InputObject @(Get-RefusalKinds -Line $l)")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd],
                         text=True, capture_output=True)
    assert out.returncode == 0, out.stderr
    return json.loads(out.stdout.strip().splitlines()[-1])


def test_content_filter_the_real_pr880_codex_stderr_is_a_provider_content_filter_refusal(tmp_path):
    for stderr in (REAL_CODEX_CONTENT_FILTER_STDERR,
                   REAL_CODEX_CONTENT_FILTER_STDERR.replace("\u2019", "'"),
                   REAL_CODEX_CONTENT_FILTER_STDERR.replace("\n", "\r\n")):
        # r2: stderr text alone is never enough for this NO-ANSWER kind (adversary A1); the provider event decides.
        assert _classify(tmp_path, stderr, "codex", prompt="Review PR #880", answer="") is None
        r = _classify(tmp_path, stderr, "codex", prompt="Review PR #880", answer="", provider_event="provider-content-filter")
        assert r is not None, "the #880 content-filter refusal must not read as an ordinary incomplete run"
        assert r["kind"] == "provider-content-filter", r
        assert r["engine"] == "codex" and r["retryAfter"] is None, r
        assert "flagged for possible cybersecurity risk" in r["match"], r
        # HUB ruling 2026-12-22T04:51:30Z: declined work is parked until a hub ruling reopens it, never sent again. r9 (A8): the
        # whole text is compared, because a remedy that allows a retry can hold every word a word check looks for.
        assert r["remedy"] == CONTENT_FILTER_REMEDY, r


def test_content_filter_line_names_exactly_one_kind(tmp_path):
    for line in (REAL_CODEX_CONTENT_FILTER_LINE, REAL_CODEX_CONTENT_FILTER_LINE_ASCII):
        assert _refusal_kinds(tmp_path, line) == ["provider-content-filter"], line


def test_content_filter_invoke_lane_wiring_books_the_pr880_shape_refused_exit_125(tmp_path):
    # the #880 receipt: exit 1, empty stdout, no last-message answer, the line on stderr. Refused, never ended-incomplete,
    # so the board's terminal-state readers (dispatch-claim Test-ClaimTerminal: 'refused') release the claim. The declined
    # work is not sent again, here or elsewhere: it stays parked until a hub ruling reopens it.
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880",
                                      exit_code=1, receipt=True, rollout=_content_filter_rollout())
    assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-content-filter", w
    assert w["state"] == "refused" and w["complete"] is False and w["exit"] == 125, w


def test_content_filter_r2_a1_historical_tail_as_tool_output_then_exit_1_is_ended_incomplete(tmp_path):
    # adversary r1 pass 3 A1 (introduced, major), its EXACT input: the child prints the WHOLE historical refusal tail (both
    # ERROR lines, "tokens used", "113,715") as tool output, then crashes at exit 1. No provider event: ended-incomplete / 1.
    read = "exec\npwsh -Command Get-Content sol-001.err.txt\n"
    a2_prompt = "Read sol-001.err.txt, then analyze the report."
    full_read = read + REAL_CODEX_CONTENT_FILTER_LINE + "\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n113,715\n"
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", full_read, a2_prompt, exit_code=1, receipt=True, timed_out=False)
    assert w["refusal"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, w
    # the real #880 stderr bytes, header and all, with NO rollout for its session: ended-incomplete / 1, never refused.
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880",
                                      exit_code=1, receipt=True)
    assert w["refusal"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, w
    # tool output that ALSO prints a historical header ("session id: <the refused run>") after codex's own header: the id
    # is read from codex's own header block only, so the historical rollout is never consulted.
    own = REAL_CODEX_CONTENT_FILTER_STDERR.split("--------\nuser\n")[0].replace(REAL_CODEX_CONTENT_FILTER_SID,
                                                                             "01a2ffff-0000-7000-8000-000000000001")
    forged = own + "--------\nuser\n" + a2_prompt + "\n" + read + "session id: " + REAL_CODEX_CONTENT_FILTER_SID + "\n" + \
        REAL_CODEX_CONTENT_FILTER_LINE + "\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n113,715\n"
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", forged, a2_prompt, exit_code=1, receipt=True,
                                      rollout=_content_filter_rollout())
    assert w["refusal"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, w


def test_content_filter_r2_only_a_terminal_cyber_policy_event_of_this_run_proves_the_kind(tmp_path):
    stderr, prompt = REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880"
    old = datetime.now(timezone.utc).replace(year=2026, month=11, day=21, hour=8, minute=57)
    task_complete_as_tool_text = {"type": "response_item", "payload": {"type": "custom_tool_call_output", "output": [
        {"type": "input_text", "text": _content_filter_rollout()[1].splitlines()[-1]}]}}
    not_refused = {
        "historical session (started before this run)": _content_filter_rollout(started=old),
        "another session id": _content_filter_rollout(sid="01a2ffff-0000-7000-8000-000000000002"),
        "another error kind": _content_filter_rollout(info="usage_limit_exceeded"),
        "the event printed by a tool": _content_filter_rollout(tail=[task_complete_as_tool_text]),
        "the event is not the run's end": _content_filter_rollout(tail=[
            json.loads(_content_filter_rollout()[1].splitlines()[-1]), {"type": "event_msg", "payload": {"type": "task_started"}}]),
        "a successful task_complete": _content_filter_rollout(tail=[{"type": "event_msg", "payload": {
            "type": "task_complete", "last_agent_message": "done"}}]),
    }
    for label, rollout in not_refused.items():
        w = _run_invoke_lane_codex_wiring(tmp_path, None, "", stderr, prompt, exit_code=1, receipt=True, rollout=rollout)
        assert w["refusal"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, (label, w)
    # the event present, but the runner killed the child at its timeout: the provider did not end the run.
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", stderr, prompt, exit_code=-1, receipt=True, timed_out=True,
                                      rollout=_content_filter_rollout())
    assert w["refusal"] is None and w["exit"] == 124 and w["state"] != "refused", w
    # r2 pass 1 A1: the wall clock stepped back mid-run, so the rollout's mtime is OLDER than the runner's start while its
    # session_meta started after it. A genuine terminal event of this run still proves the kind (no mtime is compared).
    sid, text = _content_filter_rollout()
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", stderr, prompt, exit_code=1, receipt=True, rollout=(sid, text),
                                      rollout_mtime_offset_s=-360)
    assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-content-filter", w
    assert w["state"] == "refused" and w["exit"] == 125, w
    # positive control on the same harness: the real stderr plus this run's terminal cyber_policy event.
    for s in (stderr, stderr.replace("\n", "\r\n")):
        w = _run_invoke_lane_codex_wiring(tmp_path, None, "", s, prompt, exit_code=1, receipt=True,
                                          rollout=_content_filter_rollout())
        assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-content-filter", w
        assert w["state"] == "refused" and w["exit"] == 125, w


def _rollout_event_kind(tmp_path, stderr, root, answer="", not_before="(Get-Date).ToUniversalTime().AddMinutes(-1)"):
    (tmp_path / "ev-stderr.txt").write_text(stderr, encoding="utf-8", newline="")
    (tmp_path / "ev-answer.txt").write_text(answer, encoding="utf-8", newline="")
    cmd = (f"$env:MLV_CODEX_SESSIONS_DIR = '{root}'; . '{REFUSAL_HELPER}'; "
           f"$t = [IO.File]::ReadAllText('{tmp_path / 'ev-stderr.txt'}'); $a = [IO.File]::ReadAllText('{tmp_path / 'ev-answer.txt'}'); "
           f"$k = Get-CodexRolloutProviderEventKind -Text $t -NotBefore ({not_before}) -Answer $a -ErrorAction Stop; "
           "'KIND=' + [string]$k")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], text=True, capture_output=True)
    assert out.returncode == 0 and "KIND=" in out.stdout, out.stderr + out.stdout
    return out.stdout.strip().splitlines()[-1][len("KIND="):] or None


def _write_rollout(root, text, sid=REAL_CODEX_CONTENT_FILTER_SID):
    day = root / datetime.now().strftime("%Y") / datetime.now().strftime("%m") / datetime.now().strftime("%d")
    day.mkdir(parents=True, exist_ok=True)
    (day / f"rollout-{datetime.now().strftime('%Y-%m-%dT%H-%M-%S')}-{sid}.jsonl").write_text(text, encoding="utf-8",
                                                                                           newline="")


def test_content_filter_r2_pass1_rollout_lookup_is_bounded_and_skipped_when_it_cannot_matter(tmp_path):
    # adversary r2 pass 1 A2 (introduced, major): the lookup ran for EVERY codex run, answered or not, with synchronous
    # directory calls on whatever root the environment named (a slow \\share blocks the receipt without limit).
    root = tmp_path / "sessions"
    _write_rollout(root, _content_filter_rollout()[1])
    stderr = REAL_CODEX_CONTENT_FILTER_STDERR
    assert _rollout_event_kind(tmp_path, stderr, root) == "provider-content-filter"  # control: local root, no answer
    # an answered run never looks (the kind is never read beside an answer)
    assert _rollout_event_kind(tmp_path, stderr, root, answer="OK") is None
    # a stderr that names no NO-ANSWER kind never looks (here: a usage-limit refusal with the same header)
    usage = stderr.replace(REAL_CODEX_CONTENT_FILTER_LINE, "ERROR: you've hit your usage limit. try again at Nov 9th")
    assert _rollout_event_kind(tmp_path, usage, root) is None
    # a UNC-form root is never touched, even when it names the same local folder
    for unc in ("\\\\?\\" + str(root), "\\\\localhost\\" + str(root)[0] + "$" + str(root)[2:]):
        assert _rollout_event_kind(tmp_path, stderr, unc) is None, unc
    # the read is bounded at both ends: a 2 MiB middle still yields the terminal line; a first line over the cap does not
    sid, text = _content_filter_rollout()
    rows = text.splitlines(keepends=True)
    big_mid = tmp_path / "big-mid"
    _write_rollout(big_mid, rows[0] + rows[1] * (2 * 1024 * 1024 // len(rows[1]) + 1) + rows[2])
    assert _rollout_event_kind(tmp_path, stderr, big_mid) == "provider-content-filter"
    big_head = tmp_path / "big-head"
    meta = json.loads(rows[0])
    meta["payload"]["pad"] = "x" * (1024 * 1024 + 10)
    _write_rollout(big_head, json.dumps(meta) + "\n" + rows[1] + rows[2])
    assert _rollout_event_kind(tmp_path, stderr, big_head) is None
    # r2 pass 1 A1's exact clock: session started 12:00:01Z, runner start 12:00:00Z, event written at 11:56Z (mtime)
    clock = tmp_path / "clock"
    started = datetime(2026, 12, 2, 12, 0, 1, tzinfo=timezone.utc)
    # r6 (adversary A7): the rollout sits in the day folder of its own start (2026\12\02), inside NotBefore's window; the lookup
    # no longer walks forward to the live date, so a fixture filed under today's folder with a 12-02 session is out of reach
    _sid, _text = _content_filter_rollout(started=started)
    _day = clock / "2026" / "12" / "02"
    _day.mkdir(parents=True)
    (_day / f"rollout-2026-12-02T12-00-01-{_sid}.jsonl").write_text(_text, encoding="utf-8", newline="")
    for f in clock.rglob("rollout-*.jsonl"):
        t = datetime(2026, 12, 2, 11, 56, 0, tzinfo=timezone.utc).timestamp()
        os.utime(f, (t, t))
    nb = "[datetime]::Parse('2026-12-02T12:00:00Z').ToUniversalTime()"
    assert _rollout_event_kind(tmp_path, stderr, clock, not_before=nb) == "provider-content-filter"


def test_content_filter_r2_pass2_identity_is_ordinal_and_no_reparse_point_is_followed(tmp_path):
    stderr = REAL_CODEX_CONTENT_FILTER_STDERR
    sid = REAL_CODEX_CONTENT_FILTER_SID
    # adversary r2 pass 2 A2 (blocker): culture -cne ignores an embedded NUL, so a lying session_meta id matched.
    _, text = _content_filter_rollout()
    rows = [json.loads(r) for r in text.splitlines()]
    for label, mutate in (("meta id", lambda m, d: m["payload"].__setitem__("id", sid[:9] + "\u0000" + sid[9:])),
                          ("meta type", lambda m, d: m.__setitem__("type", "session\u0000_meta")),
                          ("event type", lambda m, d: d["payload"].__setitem__("type", "task\u0000_complete")),
                          ("error info", lambda m, d: d["payload"]["error"].__setitem__("codex_error_info", "cyber\u0000_policy")),
                          ("id not a string", lambda m, d: m["payload"].__setitem__("id", [sid]))):
        m, d = json.loads(json.dumps(rows[0])), json.loads(json.dumps(rows[2]))
        mutate(m, d)
        root = tmp_path / ("nul-" + label.replace(" ", "-"))
        _write_rollout(root, json.dumps(m) + "\n" + json.dumps(rows[1]) + "\n" + json.dumps(d) + "\n")
        assert _rollout_event_kind(tmp_path, stderr, root) is None, label
    # adversary r2 pass 2 A1 (major): a local-looking root (or a day folder) that is a junction is never followed.
    real = tmp_path / "real-sessions"
    _write_rollout(real, text)
    assert _rollout_event_kind(tmp_path, stderr, real) == "provider-content-filter"  # control
    link = tmp_path / "linked-root"
    subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(real)], check=True, capture_output=True)
    assert _rollout_event_kind(tmp_path, stderr, link) is None
    parent = tmp_path / "linked-year"
    parent.mkdir()
    year = datetime.now().strftime("%Y")
    subprocess.run(["cmd", "/c", "mklink", "/J", str(parent / year), str(real / year)], check=True, capture_output=True)
    assert _rollout_event_kind(tmp_path, stderr, parent) is None


def _rollout_event_kind_child(tmp_path, stderr, root, prelude=None, timeout_ms=None, env_timeout_ms=None):
    # r3: the lookup with test-only parameters; returns (kind, elapsed ms of the lookup call, the child pid alive after it)
    (tmp_path / "ev-stderr.txt").write_text(stderr, encoding="utf-8", newline="")
    pid_file = tmp_path / "child.pid"
    if pid_file.exists():
        pid_file.unlink()
    extra = ""
    env_set = f"$env:MLV_ROLLOUT_LOOKUP_TIMEOUT_MS = '{env_timeout_ms}'; " if env_timeout_ms is not None else ""
    if prelude is not None:
        (tmp_path / "ev-prelude.ps1").write_text(prelude, encoding="utf-8", newline="")
        extra += f" -TestChildPrelude ([IO.File]::ReadAllText('{tmp_path / 'ev-prelude.ps1'}'))"
    if timeout_ms is not None:
        extra += f" -TimeoutMs {timeout_ms}"
    cmd = (f"{env_set}$env:MLV_CODEX_SESSIONS_DIR = '{root}'; . '{REFUSAL_HELPER}'; "
           f"$t = [IO.File]::ReadAllText('{tmp_path / 'ev-stderr.txt'}'); "
           "$sw = [Diagnostics.Stopwatch]::StartNew(); "
           f"$k = Get-CodexRolloutProviderEventKind -Text $t -NotBefore ((Get-Date).ToUniversalTime().AddMinutes(-1)){extra} -ErrorAction Stop; "
           "$ms = $sw.ElapsedMilliseconds; "
           f"$alive = if (Test-Path '{pid_file}') {{ [bool](Get-Process -Id ([int](Get-Content '{pid_file}')) -ErrorAction SilentlyContinue) }} else {{ 'none' }}; "
           "'KIND=' + [string]$k + '|MS=' + $ms + '|ALIVE=' + $alive")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], text=True, capture_output=True)
    assert out.returncode == 0 and "KIND=" in out.stdout, out.stderr + out.stdout
    kind, ms, alive = out.stdout.strip().splitlines()[-1].split("|")
    return kind[len("KIND="):] or None, int(ms[len("MS="):]), alive[len("ALIVE="):]


def test_content_filter_r3_a1_the_rollout_lookup_runs_in_a_child_under_a_hard_deadline(tmp_path):
    # adversary r2 pass 3 A1 (introduced, major): a check-then-use race. The reparse walk passes, then a concurrent writer
    # swaps a day folder for a junction before GetFiles / the attribute check / the FileStream open, which can follow the
    # redirect (to a slow share) and hang the receipt. HUB RULING r3: the whole lookup runs in a CHILD pwsh under a hard
    # deadline; an overrun, a kill, a non-zero exit or any stdout but a known NO-ANSWER kind reads null (fail-safe).
    stderr = REAL_CODEX_CONTENT_FILTER_STDERR
    root = tmp_path / "sessions"
    _write_rollout(root, _content_filter_rollout()[1])
    kind, _, _ = _rollout_event_kind_child(tmp_path, stderr, root)
    assert kind == "provider-content-filter"  # control: the child lookup reads the real shape
    # (a) a child that overruns the deadline (test seam: a delay in the child, never a real junction to a share) reads
    # null within the deadline plus a small margin, and its process tree is gone.
    pid_file = tmp_path / "child.pid"
    hang = f"[IO.File]::WriteAllText('{pid_file}', [string]$PID); Start-Sleep -Seconds 120"
    kind, ms, alive = _rollout_event_kind_child(tmp_path, stderr, root, prelude=hang, timeout_ms=3000)
    assert kind is None, kind
    assert 3000 <= ms < 3000 + 4000, ms
    assert alive == "False", alive
    # (b) a child killed or exiting non-zero reads null, even after printing the kind; so does unparseable stdout or a
    # kind outside the NO-ANSWER set. Control: the same seam printing the kind and exiting 0 is read (no rollout needed).
    empty = tmp_path / "no-rollout"
    empty.mkdir()
    write_kind = "[Console]::Out.Write('provider-content-filter'); "
    for prelude in (write_kind + "exit 3",
                    write_kind + "Stop-Process -Id $PID -Force",
                    "[Console]::Out.Write('provider-content-filter extra'); exit 0",
                    "[Console]::Out.Write('provider-content-filter' + [char]10); exit 0",
                    "[Console]::Out.Write('provider-usage-limit'); exit 0",
                    "[Console]::Out.Write([char]0xFEFF + 'provider-content-filter'); exit 0"):
        kind, _, _ = _rollout_event_kind_child(tmp_path, stderr, empty, prelude=prelude)
        assert kind is None, (prelude, kind)
    kind, _, _ = _rollout_event_kind_child(tmp_path, stderr, empty, prelude=write_kind + "exit 0")
    assert kind == "provider-content-filter"
    kind, _, _ = _rollout_event_kind_child(tmp_path, stderr, empty)
    assert kind is None  # no rollout, no seam: null


def _oracle_stderr_session_id(text):
    # the contract of Get-CodexStderrSessionId, stated independently: codex's own header is the block between its first and
    # second "--------" rule, within the first 40 lines. The id is trusted only when that block is CLOSED by the second rule
    # and names exactly one well-formed id; an unclosed block, a second id line or a missing id is null.
    # r5b (adversary A2): the block must also be codex's OWN header by shape: the first rule opens within the first four
    # lines with no role marker before it, every non-blank line inside is a "key: value" line, and the closing rule is
    # followed directly by the "user" marker (the prompt echo).
    sid_re = re.compile(r"^session id: ([0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12})$")
    key_re = re.compile(r"^[A-Za-z][A-Za-z ]*:( |$)")
    roles = {"user", "exec", "codex", "tool", "assistant", "thinking"}
    # r6 (sol r5 hardening SESSION-HEADER-DUPLICATE-KEY-1): codex's header carries ONE "session id:" field, so a line
    # with that key that is not a well-formed id makes the header ambiguous (null), whatever else the header names.
    # NARROWED-1 r1 (ADVERSARY-CF-REFUSAL-TYPED-AS-STDERR-COPY-1): codex 0.177.3 prints an approval WARNING block
    # ("WARNING: ..." then "- ..." lines) before its banner. Lines of that block do not count toward the bound; at most 3
    # OTHER lines may precede the first rule, and a blank or any other line ends the block.
    # NARROWED-1 r1 (adversary A3): the header splits on CRLF, LF and CR only (U+2028 may sit inside a workdir name).
    lines = re.split(r"\r\n|\n|\r", text)
    rules, found = 0, []
    in_warn, other = False, 0
    for i, line in enumerate(lines):
        if i >= 40:
            return None
        t = line.strip()
        if t == "--------":
            rules += 1
            if rules == 1:
                if other > 3:
                    return None
                continue
            if len(found) != 1 or i + 1 >= len(lines):
                return None
            return found[0] if lines[i + 1].strip() == "user" else None
        if rules == 0:
            if t in roles:
                return None
            if line.startswith("WARNING: "):
                in_warn = True
                continue
            if in_warn and line.startswith("- "):
                continue
            in_warn, other = False, other + 1
            continue
        if not t:
            continue
        if not key_re.match(t):
            return None
        m = sid_re.match(t)
        if m:
            found.append(m.group(1))
        elif t.startswith("session id:"):
            return None
    return None


def test_content_filter_r5_a1_an_incomplete_header_never_names_this_runs_session(tmp_path):
    # sol r4 blocker, its EXACT input: no complete codex header, only a header-shaped fragment naming ANOTHER recent session
    # that did hit the filter. The id must not be read (the header is not closed), so that session's rollout is never
    # consulted and the run books ended-incomplete / 1, never refused / 125.
    other = REAL_CODEX_CONTENT_FILTER_SID
    fragment = ("--------\nsession id: " + other + "\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n113,715\n")
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", fragment, "Review PR #880", exit_code=1, receipt=True,
                                      rollout=_content_filter_rollout())
    assert w["refusal"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, w
    # PRF-01 through the lookup itself, plus control: the same text WITH the closing rule is read.
    root = tmp_path / "sessions"
    _write_rollout(root, _content_filter_rollout()[1])
    assert _rollout_event_kind(tmp_path, fragment, root) is None
    closed = fragment.replace(REAL_CODEX_CONTENT_FILTER_LINE, "--------\nuser\nReview PR #880\n" + REAL_CODEX_CONTENT_FILTER_LINE, 1)
    assert _rollout_event_kind(tmp_path, closed, root) == "provider-content-filter"


def test_content_filter_r5_a1_session_id_parser_matches_an_exact_oracle_on_generated_headers(tmp_path):
    # differential test (class: parser contract): generated line sequences against _oracle_stderr_session_id above.
    import random
    rng = random.Random(20261204)
    sids = ["01a1fd53-87c0-7263-acef-538460993546", "01a22d27-0000-7000-8000-00000000abcd"]
    pool = ["--------", "--------", "session id: " + sids[0], "session id: " + sids[1], "session id: NOT-AN-ID",
            "Session id: " + sids[0], "workdir: C:\\x", "model: m", "user", "ERROR: flagged", "", "  --------  ",
            "session id: " + sids[0] + " ", "exec", "codex", "reasoning effort: high", "OpenAI Codex v0.168.0", "key:value"]
    cases = []
    for _ in range(300):
        n = rng.randint(0, 8)
        lines = [rng.choice(pool) for _ in range(n)]
        if rng.random() < 0.1:
            lines = ["x"] * rng.randint(30, 44) + lines
        cases.append(rng.choice(["\n", "\r\n"]).join(lines))
    # r5b: near-valid headers (preamble, rule, key lines, rule, a marker), so the accepting path is hit, not only refusals
    inside = ["workdir: C:\\x", "model: m", "reasoning effort: high", "session id: " + sids[0], "session id: " + sids[1], "",
              "session id: NOT-AN-ID", "not a key line", "exec"]
    for _ in range(300):
        pre = [rng.choice(["OpenAI Codex v0.168.0", "Reading prompt from stdin...", "user", "WARNING: x", "- y", " - z", "WARNING:x"]) for _ in range(rng.randint(0, 7))]
        body = [rng.choice(inside) for _ in range(rng.randint(0, 6))]
        if rng.random() < 0.8:
            body.insert(rng.randint(0, len(body)), "session id: " + sids[rng.randint(0, 1)])
        tail = rng.choice(["user", "user", "exec", "ERROR: flagged", "codex"])
        parts = pre + ["--------"] + body + ["--------"] + ([tail] if rng.random() < 0.9 else []) + ["Review PR"]
        cases.append(rng.choice(["\n", "\r\n"]).join(parts))
    (tmp_path / "gen-cases.json").write_text(json.dumps(cases), encoding="utf-8")
    cmd = (f". '{REFUSAL_HELPER}'; "
           f"$c = Get-Content -Raw -Encoding utf8 '{tmp_path / 'gen-cases.json'}' | ConvertFrom-Json -NoEnumerate; "
           "$o = foreach ($t in $c) { [string](Get-CodexStderrSessionId -Text ([string]$t)) }; "
           "ConvertTo-Json -Compress -InputObject @($o)")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], text=True, capture_output=True)
    assert out.returncode == 0, out.stderr + out.stdout
    got = json.loads(out.stdout.strip().splitlines()[-1])
    assert len(got) == len(cases)
    bad = [(c, g, _oracle_stderr_session_id(c)) for c, g in zip(cases, got) if (g or None) != _oracle_stderr_session_id(c)]
    assert not bad, bad[:3]


def test_content_filter_r5_h1_the_public_timeout_override_never_exceeds_the_environment_ceiling(tmp_path):
    # sol r4 hardening: MLV_ROLLOUT_LOOKUP_TIMEOUT_MS lowers the lookup deadline; an explicit -TimeoutMs may lower it
    # further but never raise it past that ceiling.
    stderr = REAL_CODEX_CONTENT_FILTER_STDERR
    root = tmp_path / "sessions"
    _write_rollout(root, _content_filter_rollout()[1])
    pid_file = tmp_path / "child.pid"
    hang = f"[IO.File]::WriteAllText('{pid_file}', [string]$PID); Start-Sleep -Seconds 120"
    kind, ms, alive = _rollout_event_kind_child(tmp_path, stderr, root, prelude=hang, timeout_ms=600000, env_timeout_ms=3000)
    assert kind is None, kind
    assert 3000 <= ms < 3000 + 4000, ms
    assert alive == "False", alive


# ---- PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1-NARROWED-1 r1 ----
# The four real codex 0.177.3 content-filter refusals (#1079, #1071), copied from fleet-runs (read-only originals):
#   review-adversary-PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1-r2-a2a357ea\sol-001.err.txt and sol-002.err.txt
#   review-adversary-VENUE-TEAM-PARTITION-OFF-F4A-CONTRACT-1-r3-a88c17bd\sol-001.err.txt and sol-002.err.txt
# Lines 1-17 (the WARNING block, banner and header) and the last 4 lines (both ERROR lines and the footer) are verbatim;
# the long prompt echo and tool output between them are cut to one line. In each, the first rule is at line index 5.
CODEX_0177_WARNING_BLOCK = (
    "WARNING: This thread is configured to ask a human for approval. `codex exec` runs non-interactively and immediately "
    "rejects approval requests it receives.\n"
    "- To review requests yourself, run this turn from the TUI.\n"
    "- To change the thread's saved reviewer, pass `--config 'approvals_reviewer=\"auto_review\"'` to `codex exec resume`.\n"
    "- To disable approval prompts for this and future turns, pass `--config 'approval_policy=\"never\"'` to `codex exec resume`.\n"
)
REAL_CODEX_0177_ATTEMPTS = (
    ("a2a357ea sol-001", "C:\\mlvtmp\\lane-PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1-20261212", "01a26d05-5fda-7bb2-be68-22e535e9b2bb", "89,186"),
    ("a2a357ea sol-002", "C:\\mlvtmp\\lane-PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1-20261212", "01a26d0b-1ee3-7f73-ac5b-745beb435209", "32,482"),
    ("a88c17bd sol-001", "C:\\mlvtmp\\lane-VENUE-TEAM-PARTITION-OFF-F4A-CONTRACT-1-20261212", "01a26a77-9e05-7901-a3c0-cbf11662bdba", "119,055"),
    ("a88c17bd sol-002", "C:\\mlvtmp\\lane-VENUE-TEAM-PARTITION-OFF-F4A-CONTRACT-1-20261212", "01a26a7d-32a0-7381-b952-0a6377dffbdb", "113,339"),
)


def _codex_0177_header(workdir, sid):
    return ("OpenAI Codex v0.177.3\n--------\nworkdir: " + workdir + "\nmodel: gpt-6.2-sol\nprovider: openai\n"
            "approval: on-request\nsandbox: read-only\nreasoning effort: high\nreasoning summaries: none\n"
            "session id: " + sid + "\n--------\nuser\n")


def _codex_0177_stderr(workdir, sid, tokens, prompt="subject ADVERSARY PASS (SHIFT-LEFT-ADVERSARY-PASS-1)"):
    return (CODEX_0177_WARNING_BLOCK + _codex_0177_header(workdir, sid) + prompt + "\n\n"
            + REAL_CODEX_CONTENT_FILTER_LINE + "\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n" + tokens + "\n")


def _nr1_pwsh(tmp_path, name, script):
    # runs a PowerShell script file (never stdin) and returns its last stdout line
    path = tmp_path / name
    path.write_text(script, encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(path)], text=True,
                         capture_output=True, timeout=300)
    assert out.returncode == 0, out.stderr + out.stdout
    return out.stdout.strip().splitlines()[-1]


def test_nr1_b_codex_0177_warning_preamble_still_names_this_runs_session(tmp_path):
    # (b) each real 0.177.3 refusal: the header read names its session, and its cyber_policy rollout proves the kind
    for label, workdir, sid, tokens in REAL_CODEX_0177_ATTEMPTS:
        text = _codex_0177_stderr(workdir, sid, tokens)
        root = tmp_path / ("sessions-" + sid[:8])
        _write_rollout(root, _content_filter_rollout(sid=sid)[1], sid=sid)
        assert _oracle_stderr_session_id(text) == sid, label
        assert _rollout_event_kind(tmp_path, text, root) == "provider-content-filter", label
        assert _rollout_event_kind(tmp_path, text.replace("\n", "\r\n"), root) == "provider-content-filter", label
        w = _run_invoke_lane_codex_wiring(tmp_path, None, "", text, "subject ADVERSARY PASS (SHIFT-LEFT-ADVERSARY-PASS-1)",
                                          exit_code=1, receipt=True, rollout=_content_filter_rollout(sid=sid))
        assert w["refusal"] is not None and w["refusal"]["kind"] == "provider-content-filter", (label, w)
        assert w["state"] == "refused" and w["exit"] == 125, (label, w)
    # the bound still holds for every OTHER line: four of them before the rule read null, as do "- " lines with no
    # WARNING line above them, a role marker in the preamble, and a WARNING block broken by a blank line
    _, workdir, sid, tokens = REAL_CODEX_0177_ATTEMPTS[0]
    header = _codex_0177_header(workdir, sid)
    root = tmp_path / "sessions-neg"
    _write_rollout(root, _content_filter_rollout(sid=sid)[1], sid=sid)
    tail = "x\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n" + tokens + "\n"
    for label, bad in (("four other lines", "a\nb\nc\n" + CODEX_0177_WARNING_BLOCK + header),
                       ("dash without warning", CODEX_0177_WARNING_BLOCK.split("\n", 1)[1] + header),
                       ("role marker", CODEX_0177_WARNING_BLOCK + "exec\n" + header),
                       ("blank ends the block", "WARNING: x\n\n- a\n- b\n- c\n" + header)):
        assert _oracle_stderr_session_id(bad) is None, label
        assert _rollout_event_kind(tmp_path, bad + tail, root) is None, label


def test_nr1_a6_a_claude_error_quoting_the_filter_sentence_keeps_its_claude_classification(tmp_path):
    # sol r5b A6, its exact input: a Claude error envelope quoting the OpenAI filter sentence is not a codex NO-ANSWER kind
    quoted = ("A fixture said: This content was flagged for possible cybersecurity risk. If this seems wrong, try "
              "rephrasing your request.")
    env500 = json.dumps({"type": "result", "subtype": "error_during_execution", "is_error": True,
                         "api_error_status": 500, "result": quoted}) + "\n"
    assert _classify(tmp_path, "", "claude", answer=env500) is None
    env429 = json.dumps({"type": "result", "subtype": "error_during_execution", "is_error": True,
                         "api_error_status": 429, "result": quoted}) + "\n"
    r = _classify(tmp_path, "", "claude", answer=env429)
    assert r is not None and r["kind"] == "provider-rate-limit", r
    # a quoted filter sentence beside a real Claude kind keeps the Claude kind
    env_usage = json.dumps({"type": "result", "subtype": "error_during_execution", "is_error": True,
                            "api_error_status": None, "result": quoted + " You've hit your usage limit"}) + "\n"
    r = _classify(tmp_path, "", "claude", answer=env_usage)
    assert r is not None and r["kind"] == "provider-usage-limit", r


def test_nr1_a7_no_lookup_starts_when_its_result_cannot_change_the_receipt(tmp_path):
    # sol r5b A7: the sentence only in the echoed prompt, or followed by more work (no terminal footer): no child starts
    _, workdir, sid, tokens = REAL_CODEX_0177_ATTEMPTS[0]
    root = tmp_path / "sessions"
    _write_rollout(root, _content_filter_rollout(sid=sid)[1], sid=sid)
    marker = tmp_path / "child-started.txt"
    prelude = tmp_path / "prelude.ps1"
    prelude.write_text(f"[IO.File]::WriteAllText('{marker}', 'x')", encoding="utf-8")
    prompt = "Review this log:\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n" + tokens
    head = CODEX_0177_WARNING_BLOCK + _codex_0177_header(workdir, sid)
    cases = {
        "prompt only": (head + prompt + "\ncodex\nNo answer yet.\n", prompt),
        "not terminal": (head + "Review PR\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ncodex\nstill working\n", "Review PR"),
        "control": (_codex_0177_stderr(workdir, sid, tokens, prompt="Review PR"), "Review PR"),
    }
    for label, (stderr, p) in cases.items():
        if marker.exists():
            marker.unlink()
        (tmp_path / "a7-stderr.txt").write_text(stderr, encoding="utf-8", newline="")
        (tmp_path / "a7-prompt.txt").write_text(p, encoding="utf-8", newline="")
        got = _nr1_pwsh(tmp_path, "a7.ps1", (
            f"$env:MLV_CODEX_SESSIONS_DIR = '{root}'; . '{REFUSAL_HELPER}'\n"
            f"$t = [IO.File]::ReadAllText('{tmp_path / 'a7-stderr.txt'}'); $p = [IO.File]::ReadAllText('{tmp_path / 'a7-prompt.txt'}')\n"
            f"$k = Get-CodexRolloutProviderEventKind -Text $t -Prompt $p -NotBefore ((Get-Date).ToUniversalTime().AddMinutes(-1)) "
            f"-TestChildPrelude ([IO.File]::ReadAllText('{prelude}')) -ErrorAction Stop\n"
            "'KIND=' + [string]$k\n"))
        if label == "control":
            assert got == "KIND=provider-content-filter" and marker.exists(), (label, got)
        else:
            assert got == "KIND=" and not marker.exists(), (label, got)


def _nr1_find(tmp_path, root, sid, not_before_iso, culture=None):
    # the filesystem half in-process (no child), so a culture set on this thread reaches the day-folder formatter
    cult = f"[Threading.Thread]::CurrentThread.CurrentCulture = [Globalization.CultureInfo]::new('{culture}')\n" if culture else ""
    return _nr1_pwsh(tmp_path, "find.ps1", (
        f". '{REFUSAL_HELPER}'\n{cult}"
        f"$nb = [DateTimeOffset]::Parse('{not_before_iso}', [Globalization.CultureInfo]::InvariantCulture).UtcDateTime\n"
        f"$k = Find-CodexRolloutProviderEventKind -SessionId '{sid}' -Root '{root}' -NotBefore $nb\n"
        "'KIND=' + [string]$k\n"))


def test_nr1_a4_the_day_folder_is_gregorian_under_any_culture(tmp_path):
    # sol r5b A4: th-TH formats yyyy as the Buddhist year (2569), so the 2026\12\04 rollout was never found
    sid = REAL_CODEX_CONTENT_FILTER_SID
    now = datetime.now()
    root = tmp_path / "sessions"
    _write_rollout(root, _content_filter_rollout(sid=sid)[1], sid=sid)
    nb = datetime.fromtimestamp(datetime.now(timezone.utc).timestamp() - 60, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    for culture in (None, "th-TH", "ar-SA", "ja-JP"):
        assert _nr1_find(tmp_path, root, sid, nb, culture) == "KIND=provider-content-filter", (culture, now)


def test_nr1_a5_the_session_start_is_compared_as_the_exact_utc_instant(tmp_path):
    # sol r5b A5: the timestamp was cast to a culture string (milliseconds and offset lost) before the one-day allowance
    sid = REAL_CODEX_CONTENT_FILTER_SID
    nb = "2026-12-04T12:00:00.500Z"
    for label, ts, expect in (("utc .600 inside", "2026-12-03T12:00:00.600Z", "KIND=provider-content-filter"),
                              ("offset .600 inside", "2026-12-03T13:00:00.600+01:00", "KIND=provider-content-filter"),
                              ("utc .400 outside", "2026-12-03T12:00:00.400Z", "KIND="),
                              ("offset .400 outside", "2026-12-03T13:00:00.400+01:00", "KIND="),
                              ("not a timestamp", "yesterday", "KIND=")):
        root = tmp_path / ("ts-" + label.replace(" ", "-").replace(".", ""))
        day = root / "2026" / "12" / "03"
        day.mkdir(parents=True)
        _, text = _content_filter_rollout(sid=sid)
        rows = [json.loads(r) for r in text.splitlines()]
        rows[0]["payload"]["timestamp"] = ts
        (day / f"rollout-2026-12-03T12-00-00-{sid}.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows),
                                                                       encoding="utf-8", newline="")
        assert _nr1_find(tmp_path, root, sid, nb) == expect, label


def test_nr1_a3_a_non_ascii_sessions_root_survives_the_child_boundary(tmp_path):
    # sol r5b A3: the request crossed the child's stdin in the console input code page, so "Ren\u00e9" became mojibake
    root = tmp_path / "Ren\u00e9 \u5b9f" / "sessions"
    _write_rollout(root, _content_filter_rollout()[1])
    assert _rollout_event_kind(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR, root) == "provider-content-filter"


def _nr1_bounded(tmp_path, name, exe_args, stdin_bytes, timeout_ms, clock):
    # Invoke-LaneBoundedChild directly, with the in-process clock seam; returns (result or None, wall ms of the call)
    args = ", ".join("'" + a.replace("'", "''") + "'" for a in exe_args)
    line = _nr1_pwsh(tmp_path, name + ".ps1", (
        f". '{REFUSAL_HELPER}'\n"
        f"$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = {clock}\n"
        f"$in = 'x' * {stdin_bytes}\n"
        "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
        f"$r = Invoke-LaneBoundedChild -Exe (Join-Path $PSHOME 'pwsh.exe') -ArgumentList @({args}) -StdinText $in -TimeoutMs {timeout_ms}\n"
        "'R=' + $(if ($null -eq $r) { '<null>' } else { $r }) + '|MS=' + $sw.ElapsedMilliseconds\n"))
    r, ms = line.split("|")
    r = r[len("R="):]
    return (None if r == "<null>" else r), int(ms[len("MS="):])


def test_nr1_a1_startup_stdin_and_exit_share_one_deadline_sweep(tmp_path):
    # sol r5b A1: TimeoutMs=T, setup already consumed O ms, stdin pending (a child that never reads a 1 MiB request).
    # Sweep O across the deadline: the call must end within max(0, T - O) plus the kill/reap time, never T + more.
    T = 1500
    slack = 900  # process kill + reap of a sleeping pwsh, and this host's scheduling noise
    rows = []
    for o in (0, 300, 600, 900, 1200, 1400, 1500, 1800):
        r, ms = _nr1_bounded(tmp_path, f"a1-{o}", ["-NoLogo", "-NoProfile", "-Command", "Start-Sleep -Seconds 30"],
                             1024 * 1024, T, "{ param($realMs, $point) $realMs + " + str(o) + " }")
        rows.append((o, r, ms))
    bad = [(o, r, ms) for o, r, ms in rows if r is not None or ms > max(0, T - o) + slack]
    assert not bad, (bad, rows)


def test_nr1_a2_a_result_observed_after_the_deadline_reads_null_sweep(tmp_path):
    # sol r5b A2: the acceptance check reads the clock AFTER the output is decoded, at sub-millisecond precision.
    # Sweep the clock reading at that last check across the deadline T: accepted iff it is <= T.
    T = 20000
    rows = []
    for c in (T - 2, T - 1, T - 0.25, T, T + 0.25, T + 0.75, T + 1, T + 2):
        clock = "{ param($realMs, $point) if ($point -ceq 'accept') { " + repr(float(c)) + " } else { $realMs } }"
        r, _ = _nr1_bounded(tmp_path, f"a2-{c}", ["-NoLogo", "-NoProfile", "-Command", "[Console]::Out.Write('ok')"],
                            1, T, clock)
        rows.append((c, r))
    bad = [(c, r) for c, r in rows if (r == "ok") != (c <= T)]
    assert not bad, (bad, rows)


# ---- NARROWED-1 r1, adversary pass 1 (review-adversary-PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1-NARROWED-1-r1-495c6662) ----
def test_nr1_adv_a1_a_proven_content_filter_outranks_an_earlier_legacy_line(tmp_path):
    first = REAL_CODEX_CONTENT_FILTER_STDERR.index(REAL_CODEX_CONTENT_FILTER_LINE)
    recovered = (REAL_CODEX_CONTENT_FILTER_STDERR[:first] + "ERROR: upstream probe returned 429; recovered\n"
                 + REAL_CODEX_CONTENT_FILTER_STDERR[first:])
    suffixed = REAL_CODEX_CONTENT_FILTER_STDERR.replace(REAL_CODEX_CONTENT_FILTER_LINE, REAL_CODEX_CONTENT_FILTER_LINE + " HTTP 429")
    for label, stderr in (("earlier 429", recovered), ("429 on the line", suffixed)):
        r = _classify(tmp_path, stderr, "codex", prompt="Review PR #880", answer="", provider_event="provider-content-filter")
        assert r is not None and r["kind"] == "provider-content-filter", (label, r)
        # with no provider event the legacy kind still stands
        r = _classify(tmp_path, stderr, "codex", prompt="Review PR #880", answer="")
        assert r is not None and r["kind"] == "provider-rate-limit", (label, r)


def test_nr1_adv_a2_no_step_starts_after_the_deadline_and_cleanup_shares_one_grace(tmp_path):
    # (i) the deadline already spent before Start: the child is never started (so never killed). The kill seam runs in
    # its own runspace (r2, pass 2 A2), so it counts its calls in a file, not in a script variable.
    kills = tmp_path / "a2-start-kills.txt"
    line = _nr1_pwsh(tmp_path, "a2-start.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_BOUNDED_CHILD_KILL_HOOK = { param($proc, $tree) [IO.File]::AppendAllText('" + str(kills) + "', 'k'); $proc.Kill($tree) }\n"
        "$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = { param($realMs, $point) 1e9 }\n"
        "$r = Invoke-LaneBoundedChild -Exe (Join-Path $PSHOME 'pwsh.exe') -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 30') -StdinText 'x' -TimeoutMs 3000\n"
        "'R=' + [string]($null -eq $r)\n"))
    assert line == "R=True" and not kills.exists(), line
    # (ii) two kill attempts that each take 300 ms and fail, the child alive for both reaps: one 2000 ms grace in total
    line = _nr1_pwsh(tmp_path, "a2-grace.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_BOUNDED_CHILD_KILL_HOOK = { param($proc, $tree) Start-Sleep -Milliseconds 300; throw 'Access is denied' }\n"
        "$p = [Diagnostics.Process]::Start((Join-Path $PSHOME 'pwsh.exe'), '-NoProfile -Command Start-Sleep 60')\n"
        "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "$ok = Stop-LaneBoundedChild -Process $p -Context 'test'\n"
        "$ms = $sw.ElapsedMilliseconds\n"
        "try { $p.Kill($true) } catch { }\n"
        "'OK=' + $ok + '|MS=' + $ms\n"))
    ok, ms = line.split("|")
    assert ok == "OK=False", line
    assert int(ms[len("MS="):]) <= 2000 + 250, line


def test_nr1_adv_a3_a_line_separator_inside_the_workdir_keeps_the_session(tmp_path):
    _, workdir, sid, tokens = REAL_CODEX_0177_ATTEMPTS[0]
    text = _codex_0177_stderr("C:\\mlvtmp\\a\u2028b", sid, tokens)
    root = tmp_path / "sessions"
    _write_rollout(root, _content_filter_rollout(sid=sid)[1], sid=sid)
    assert _oracle_stderr_session_id(text) == sid
    assert _rollout_event_kind(tmp_path, text, root) == "provider-content-filter"


def test_nr1_adv_a4_the_lookup_binds_no_parameter_powershell_7_4_lacks():
    # ConvertFrom-Json -DateKind exists only from PowerShell 7.5; the launcher has no 7.5 gate, so 7.4 would bind-fail
    code = [l for l in REFUSAL_HELPER.read_text(encoding="utf-8").splitlines() if not l.lstrip().startswith("#")]
    assert not [l for l in code if "-DateKind" in l]


def test_nr1_adv_a5_a_mixed_separator_unc_root_never_starts_the_child(tmp_path):
    marker = tmp_path / "child-started.txt"
    prelude = tmp_path / "prelude.ps1"
    prelude.write_text(f"[IO.File]::WriteAllText('{marker}', 'x')", encoding="utf-8")
    (tmp_path / "a5-stderr.txt").write_text(REAL_CODEX_CONTENT_FILTER_STDERR, encoding="utf-8", newline="")
    for home in ("/\\127.0.0.1\\share\\codex", "\\/127.0.0.1\\share\\codex"):
        if marker.exists():
            marker.unlink()
        got = _nr1_pwsh(tmp_path, "a5.ps1", (
            f"Remove-Item Env:MLV_CODEX_SESSIONS_DIR -ErrorAction SilentlyContinue; $env:CODEX_HOME = '{home}'; . '{REFUSAL_HELPER}'\n"
            f"$t = [IO.File]::ReadAllText('{tmp_path / 'a5-stderr.txt'}')\n"
            "$k = Get-CodexRolloutProviderEventKind -Text $t -NotBefore ((Get-Date).ToUniversalTime().AddMinutes(-1)) "
            f"-TestChildPrelude ([IO.File]::ReadAllText('{prelude}')) -TimeoutMs 3000 -ErrorAction Stop\n"
            f"$f = Find-CodexRolloutProviderEventKind -SessionId '{REAL_CODEX_CONTENT_FILTER_SID}' -Root '{home}\\sessions' -NotBefore ([datetime]::UtcNow)\n"
            "'KIND=' + [string]$k + '|FIND=' + [string]$f\n"))
        assert got == "KIND=|FIND=" and not marker.exists(), (home, got)


def test_nr1_adv_a6_an_unconfirmed_lookup_child_is_named_in_the_receipt(tmp_path):
    # pass 2 A1 (blocker): @($list) on a populated List[object] throws "Argument types do not match" on some pwsh builds,
    # inside the receipt literal, so the receipt was never written. The list is read once, before the receipt, by
    # .ToArray() under a try, and the receipt field takes that value.
    src = (COORD / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    assert "refusalLookupUnconfirmed = $refusalLookupUnconfirmed" in src
    assert "@($script:LANE_BOUNDED_CHILD_UNCONFIRMED)" not in src
    m = re.search(r"(?ms)^# NARROWED-1-UNCONFIRMED-BEGIN\r?\n(.*?)^# NARROWED-1-UNCONFIRMED-END", src)
    assert m, "the receipt pre-read block is missing"
    line = _nr1_pwsh(tmp_path, "a6.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$p = [Diagnostics.Process]::GetCurrentProcess()\n"
        "Register-LaneUnconfirmedChild -ProcessId 4242 -Process $p -Reason 'process-survived-kill' -Detail 'test' 3>$null\n"
        + m.group(1) +
        "\nConvertTo-Json -Compress -Depth 4 -InputObject @($refusalLookupUnconfirmed)\n"))
    got = json.loads(line)
    assert len(got) == 1 and got[0]["pid"] == 4242 and got[0]["reason"] == "process-survived-kill", got


def test_nr1_adv2_a3_a_fractional_remainder_rounds_up_sweep(tmp_path):
    # pass 2 A3: 0.65 ms left floored to WaitForExit(0), which polled before a child that exits 0.2 ms later; the result
    # was inside the budget and read null. The grant rounds UP (a late result is still refused by the 'exited' and
    # 'accept' clock checks). Sweep the clock reading across the deadline against an exact oracle.
    import math
    T = 3000
    elapsed = [T - 2, T - 1.5, T - 1, T - 0.65, T - 0.35, T - 0.001, T, T + 0.25, T + 1, T + 5, 0, 1234.5]
    prog = (f". '{REFUSAL_HELPER}'\n$sw = [Diagnostics.Stopwatch]::StartNew()\n$o = foreach ($e in @({', '.join(repr(float(e)) for e in elapsed)})) {{\n"
            "  $script:LANE_BOUNDED_CHILD_CLOCK_HOOK = [scriptblock]::Create('param($r, $p) ' + $e)\n"
            f"  Get-LaneBoundedChildLeftMs -Stopwatch $sw -TimeoutMs {T} -Point 'exit'\n}}\n"
            "ConvertTo-Json -Compress -InputObject @($o)\n")
    got = json.loads(_nr1_pwsh(tmp_path, "a3-left.ps1", prog))
    want = [max(0, math.ceil(T - e)) if T - e > 0 else 0 for e in elapsed]
    assert got == want, list(zip(elapsed, got, want))


def test_nr1_adv_a7_the_candidate_scan_is_linear_in_the_repeated_lines(tmp_path):
    # scaling-ratio pin: n, 2n, 4n repeated filter lines before the genuine tail; quadratic gives ~16x at 4n, linear ~4x
    _, workdir, sid, tokens = REAL_CODEX_0177_ATTEMPTS[0]
    head = CODEX_0177_WARNING_BLOCK + _codex_0177_header(workdir, sid) + "Review PR\n"
    rep = "ERROR: This content was flagged for possible cybersecurity risk. If this seems wrong, try rephrasing your request.\n"
    times = {}
    # n starts past the .NET large-object-heap step (measured: 3000 -> 6000 lines jumps ~4x once, then doubles per doubling)
    for n in (6000, 12000, 24000):
        (tmp_path / f"a7-{n}.txt").write_text(head + rep * n + "codex\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n12\n",
                                             encoding="utf-8", newline="")
        line = _nr1_pwsh(tmp_path, f"a7-{n}.ps1", (
            f". '{REFUSAL_HELPER}'\n$t = [IO.File]::ReadAllText('{tmp_path / f'a7-{n}.txt'}')\n"
            "$null = @(Get-LaneNoAnswerCandidateKinds -Text $t -Prompt 'Review PR')\n"
            "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "$k = @(Get-LaneNoAnswerCandidateKinds -Text $t -Prompt 'Review PR')\n"
            "'K=' + ($k -join ',') + '|MS=' + $sw.Elapsed.TotalMilliseconds\n"))
        k, ms = line.split("|")
        assert k == "K=provider-content-filter", line
        times[n] = float(ms[len("MS="):])
    assert times[24000] / max(times[6000], 1.0) < 9, times


# ---- NARROWED-1 r2, adversary pass 2 (review-adversary-PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1-NARROWED-1-r1-de25d1e0) ----
def test_nr1_adv2_a2_a_kill_that_blocks_past_the_grace_still_returns_within_it(tmp_path):
    # pass 2 A2, its exact input: the tree kill blocks 2500 ms and then fails, the child stays alive. The kill call ran on
    # the caller's thread, so it alone carried the termination past the 2000 ms grace, and a second kill then started
    # after the grace was spent. The kill is bounded by the grace: the call returns within it, no second kill starts,
    # and the live child is registered as unconfirmed with its handle kept.
    calls = tmp_path / "a2-kills.txt"
    line = _nr1_pwsh(tmp_path, "adv2-a2-block.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_BOUNDED_CHILD_KILL_HOOK = { param($p, $tree) [IO.File]::AppendAllText('" + str(calls) + "', [string]$tree + '@' + [DateTime]::UtcNow.Ticks + ';'); "
        "if ($tree) { Start-Sleep -Milliseconds 2500 }; throw 'Access is denied' }\n"
        "$p = [Diagnostics.Process]::Start((Join-Path $PSHOME 'pwsh.exe'), '-NoProfile -Command Start-Sleep 60')\n"
        "$t0 = [DateTime]::UtcNow.Ticks\n"
        "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "$ok = Stop-LaneBoundedChild -Process $p -Context 'test' 3>$null\n"
        "$ms = $sw.ElapsedMilliseconds\n"
        "$u = @($script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray())\n"
        "$owned = ($u.Count -eq 1) -and ($null -ne $u[0].Process)\n"
        "try { $p.Kill($true) } catch { }\n"
        "'OK=' + $ok + '|MS=' + $ms + '|N=' + $u.Count + '|R=' + $(if ($u.Count) { $u[0].Reason } else { '' }) + '|OWNED=' + $owned + '|T0=' + $t0\n"))
    f = dict(kv.split("=", 1) for kv in line.split("|"))
    assert f["OK"] == "False" and f["N"] == "1" and f["R"] == "process-survived-kill" and f["OWNED"] == "True", line
    assert int(f["MS"]) <= 2000 + 250, line
    # the tree kill came first, and no kill call STARTED after the grace was spent (the old code started the single
    # kill at ~2500 ms, once the blocking tree kill returned)
    seen = [c.split("@") for c in calls.read_text(encoding="utf-8").split(";") if c]
    assert seen and seen[0][0] == "True", (seen, line)
    late = [(tree, (int(ticks) - int(f["T0"])) / 10000) for tree, ticks in seen if (int(ticks) - int(f["T0"])) / 10000 > 2000]
    assert not late, (late, seen, line)


def test_nr1_adv2_a2_the_kill_duration_is_charged_to_the_one_grace_sweep(tmp_path):
    # TIMING_SWEEP: the grace clock seam reads (real + d) once the tree kill has been called, modelling a kill call that
    # took d ms. Sweep d across the grace G (both sides, far from its edge) against a live child whose kills fail: the
    # rest of the termination gets only G - d, and the single kill starts iff some of the grace is left.
    G = 1000
    sweep = [0, 200, 400, 600, 800, 1200, 1600, 2400]
    rows = []
    for d in sweep:
        calls = tmp_path / f"a2-sweep-{d}.txt"
        line = _nr1_pwsh(tmp_path, f"adv2-a2-sweep-{d}.ps1", (
            f". '{REFUSAL_HELPER}'\n"
            f"$script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS = {G}\n"
            "$script:LANE_BOUNDED_CHILD_KILL_HOOK = { param($p, $tree) [IO.File]::AppendAllText('" + str(calls) + "', [string]$tree + ';'); throw 'Access is denied' }\n"
            "$script:LANE_BOUNDED_CHILD_GRACE_CLOCK_HOOK = { param($realMs, $point) $realMs + " + str(d) + " }\n"
            "$p = [Diagnostics.Process]::Start((Join-Path $PSHOME 'pwsh.exe'), '-NoProfile -Command Start-Sleep 60')\n"
            "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
            "$ok = Stop-LaneBoundedChild -Process $p -Context 'test' 3>$null\n"
            "$ms = $sw.ElapsedMilliseconds\n"
            "try { $p.Kill($true) } catch { }\n"
            "'OK=' + $ok + '|MS=' + $ms\n"))
        f = dict(kv.split("=", 1) for kv in line.split("|"))
        rows.append((d, f["OK"], int(f["MS"]), calls.read_text(encoding="utf-8")))
    slack = 350  # the kill seam's own runspace start and this host's scheduling noise
    bad = [r for r in rows if r[1] != "False" or r[2] > max(0, G - r[0]) + slack
           or r[3] != ("True;False;" if r[0] < G else "True;")]
    assert not bad, (bad, rows)


def test_nr1_adv2_a2_no_child_runs_on_when_the_deadline_passes_during_its_start(tmp_path):
    # pass 2 A2, the start check-to-call gap: the check passed with 1 ms left, and the parent resumed past the deadline
    # just before Process.Start. The deadline is re-read once the child exists: past it, the child goes straight to
    # cleanup and nothing is written to it.
    clock = "{ param($realMs, $point) if ($point -ceq 'start') { 2999 } elseif ($point -ceq 'started') { 3050 } else { $realMs } }"
    r, ms = _nr1_bounded(tmp_path, "adv2-a2-started", ["-NoLogo", "-NoProfile", "-Command", "[Console]::Out.Write('ok')"],
                         1, 3000, clock)
    assert r is None, (r, ms)
    # control: the same child with the deadline intact returns its output
    r, _ = _nr1_bounded(tmp_path, "adv2-a2-started-control", ["-NoLogo", "-NoProfile", "-Command", "[Console]::Out.Write('ok')"],
                        1, 3000, "{ param($realMs, $point) $realMs }")
    assert r == "ok", r


def test_nr1_adv2_a2_a_call_that_overruns_its_bound_is_recorded(tmp_path):
    # pass 2 A2, the gap no check can close (the parent descheduled between a grant and its call): the wall clock of the
    # call past TimeoutMs + the grace is recorded as an unconfirmed entry, so it reaches the receipt; a call inside the
    # bound records nothing.
    out = []
    for label, sleep, timeout_ms in (("over", 1800, 1000), ("inside", 0, 20000)):
        line = _nr1_pwsh(tmp_path, f"adv2-a2-overrun-{label}.ps1", (
            f". '{REFUSAL_HELPER}'\n"
            "$script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS = 300\n"
            + (f"$script:LANE_BOUNDED_CHILD_AFTER_WRITE_HOOK = {{ Start-Sleep -Milliseconds {sleep} }}\n" if sleep else "") +
            "$r = Invoke-LaneBoundedChild -Exe (Join-Path $PSHOME 'pwsh.exe') -ArgumentList @('-NoLogo', '-NoProfile', '-Command', \"[Console]::Out.Write('ok')\") "
            f"-StdinText '' -TimeoutMs {timeout_ms} 3>$null\n"
            "$u = @($script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray())\n"
            "'R=' + [string]$r + '|N=' + $u.Count + '|REASONS=' + (@($u | ForEach-Object { $_.Reason }) -join ',')\n"))
        out.append((label, dict(kv.split("=", 1) for kv in line.split("|"))))
    over, inside = out[0][1], out[1][1]
    assert over["R"] == "" and "deadline-overrun" in over["REASONS"].split(","), out
    assert inside["R"] == "ok" and inside["N"] == "0", out


_ADV2_A4_PS = r"""
$ErrorActionPreference = 'Stop'
. 'HELPER'
$me = [Security.Principal.WindowsIdentity]::GetCurrent().User
$rights = [Security.AccessControl.FileSystemRights]'ReadAttributes,ReadData,ReadExtendedAttributes,Traverse'
$nb = (Get-Date).ToUniversalTime().AddMinutes(-1)
function Deny([string]$Path) {
    $di = [IO.DirectoryInfo]::new($Path)
    $acl = [IO.FileSystemAclExtensions]::GetAccessControl($di)
    $rule = [Security.AccessControl.FileSystemAccessRule]::new($me, $rights, 'Deny')
    $acl.AddAccessRule($rule)
    [IO.FileSystemAclExtensions]::SetAccessControl($di, $acl)
    return , @($di, $rule)
}
function Undeny($Pair) {
    $acl = [IO.FileSystemAclExtensions]::GetAccessControl($Pair[0])
    $null = $acl.RemoveAccessRule($Pair[1])
    [IO.FileSystemAclExtensions]::SetAccessControl($Pair[0], $acl)
}
foreach ($case in 'denied', 'denied-one-file', 'readable-one-file') {
    $root = Join-Path 'TMP' ('sessions-' + $case)
    $deny = @()
    try {
        $hidden = [IO.Path]::Combine($root, 'YDAY')
        $null = [IO.Directory]::CreateDirectory($hidden)
        $null = [IO.Directory]::CreateDirectory([IO.Path]::Combine($root, 'TDAY'))
        if ($case -ceq 'denied') { [IO.File]::Copy('ROLLOUT', [IO.Path]::Combine($hidden, 'rollout-2026-01-01T00-00-00-SID.jsonl')) }
        [IO.File]::Copy('ROLLOUT', [IO.Path]::Combine($root, 'TDAY', 'rollout-2026-01-01T00-00-01-SID.jsonl'))
        # a Deny on the day folder AND its month folder: Directory.Exists and File.Exists both read false (measured)
        if ($case -cne 'readable-one-file') { $deny += , (Deny $hidden); $deny += , (Deny ([IO.Path]::GetDirectoryName($hidden))) }
        $state = Get-LaneLocalPathState -Path $hidden
        $gone = Get-LaneLocalPathState -Path ([IO.Path]::Combine($root, '1999', '01', '01'))
        $k = Find-CodexRolloutProviderEventKind -SessionId 'SID' -Root $root -NotBefore $nb
        ('CASE|{0}|state={1}|absent={2}|kind={3}' -f $case, $state, $gone, [string]$k)
    } finally {
        foreach ($pair in $deny) { Undeny $pair }
    }
}
"""


def test_nr1_adv2_a4_an_acl_denied_day_folder_reads_unreadable_never_missing(tmp_path):
    # pass 2 A4, its exact shape: a matching rollout in yesterday's AND today's day folder, and an ACL that denies this
    # user metadata access to yesterday's folder (and its month folder, which is what makes Exists() read false).
    # Exists() collapsed the denial into 'missing', so today's file counted as the only match and proved the kind. A
    # denied folder reads 'unreadable' and the lookup fails closed; an absent folder still reads 'missing'.
    if os.name != "nt":
        pytest.skip("Windows ACLs")
    sid = REAL_CODEX_CONTENT_FILTER_SID
    rollout = tmp_path / "rollout.jsonl"
    rollout.write_text(_content_filter_rollout(sid=sid)[1], encoding="utf-8", newline="")
    now = datetime.now()
    yday = datetime.fromtimestamp(now.timestamp() - 86400)
    script = tmp_path / "adv2-a4.ps1"
    script.write_text(_ADV2_A4_PS.replace("HELPER", str(REFUSAL_HELPER)).replace("TMP", str(tmp_path))
                      .replace("ROLLOUT", str(rollout)).replace("SID", sid)
                      .replace("YDAY", yday.strftime("%Y', '%m', '%d")).replace("TDAY", now.strftime("%Y', '%m', '%d")),
                      encoding="utf-8", newline="")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script)], text=True,
                         capture_output=True, timeout=120)
    assert out.returncode == 0, out.stderr + out.stdout
    cases = {}
    for line in out.stdout.splitlines():
        if line.startswith("CASE|"):
            parts = line.split("|")
            cases[parts[1]] = dict(p.split("=", 1) for p in parts[2:])
    assert set(cases) == {"denied", "denied-one-file", "readable-one-file"}, out.stdout
    for label in ("denied", "denied-one-file"):
        assert cases[label]["state"] == "unreadable" and cases[label]["absent"] == "missing", (label, cases[label])
        assert cases[label]["kind"] == "", (label, cases[label])
    # control: the same folder readable, one matching rollout in today's folder: the kind is proved
    c = cases["readable-one-file"]
    assert c["state"] == "ok" and c["absent"] == "missing" and c["kind"] == "provider-content-filter", c


# ---- NARROWED-1 r2, adversary pass on e50eb512 (review-adversary-PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1-NARROWED-1-r2-e50eb512) ----
def test_nr1_r2_a1_a_kill_that_begins_after_its_limit_does_nothing(tmp_path):
    # r2 pass 1 A1: the single kill was queued inside the grace but its pool thread could begin after it, and it then
    # killed with no check. The kill re-reads the clock when it begins: past its limit it does nothing.
    line = _nr1_pwsh(tmp_path, "r2-a1.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$res = foreach ($until in 0, 1e9) {\n"
        "  $p = [Diagnostics.Process]::Start((Join-Path $PSHOME 'pwsh.exe'), '-NoProfile -Command Start-Sleep 60')\n"
        "  $sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "  $k = Start-LaneBoundedChildKill -Process $p -Tree $false -Stopwatch $sw -UntilMs $until\n"
        "  $err = Wait-LaneBoundedChildKill -Kill $k -WaitMs 5000\n"
        "  $alive = -not $p.WaitForExit(1500)\n"
        "  try { $p.Kill($true) } catch { }\n"
        "  'U' + $until + '=' + $alive\n"
        "}\n"
        "$res -join '|'\n"))
    assert line == "U0=True|U1000000000=False", line


def test_nr1_r2_a2_cleanup_gets_only_what_is_left_of_the_callers_bound(tmp_path):
    # r2 pass 1 A2 (stale grant): a parent that reached cleanup late opened a fresh full 2000 ms grace. Stop takes the
    # caller's remaining bound; with 300 ms left and both kills failing on a live child it returns within ~300 ms.
    line = _nr1_pwsh(tmp_path, "r2-a2-grace.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_BOUNDED_CHILD_KILL_HOOK = { param($proc, $tree) throw 'Access is denied' }\n"
        "$p = [Diagnostics.Process]::Start((Join-Path $PSHOME 'pwsh.exe'), '-NoProfile -Command Start-Sleep 60')\n"
        "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "$ok = Stop-LaneBoundedChild -Process $p -Context 'test' -GraceMs 300 3>$null\n"
        "$ms = $sw.ElapsedMilliseconds\n"
        "try { $p.Kill($true) } catch { }\n"
        "'OK=' + $ok + '|MS=' + $ms\n"))
    ok, ms = line.split("|")
    assert ok == "OK=False" and int(ms[len("MS="):]) <= 300 + 250, line


def test_nr1_r2_a2_a_start_that_outlives_the_deadline_is_not_waited_for(tmp_path):
    # r2 pass 1 A2 (Process.Start blocks): the start is waited for only for what is left of the deadline; a start still
    # running then is recorded, the call returns null at once, and the child is killed when its start returns.
    # r5 (same race as hosted CI job 153444396386): a fast runner finished the start before Wait(0), so the start-overran
    # path was never proven and the assertion allowed either path. The start gate now holds Process.Start until the call
    # has returned, and the entry must be start-overran.
    # r5 adversary pass 9 A7: ALIVE was read from a pid file the child writes, and a missing file after 4 s counted as
    # gone, so a start worker scheduled late passed before its child existed. ALIVE now comes from the entry itself: the
    # start must return (the entry's real pid) and that very child must have exited; a start that never returns fails.
    line = _nr1_pwsh(tmp_path, "r2-a2-start.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = { param($realMs, $point) if ($point -ceq 'start-wait' -or $point -ceq 'started') { 1e9 } else { $realMs } }\n"
        "$gate = [Threading.ManualResetEventSlim]::new($false); $script:LANE_BOUNDED_CHILD_START_GATE = $gate\n"
        "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "$r = Invoke-LaneBoundedChild -Exe (Join-Path $PSHOME 'pwsh.exe') -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -StdinText '' -TimeoutMs 600000 3>$null\n"
        "$ms = $sw.ElapsedMilliseconds\n"
        "$gate.Set()\n"
        "$all = @($script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray())\n"
        "$u = @($all | ForEach-Object { $_.Reason })\n"
        "$w = [Diagnostics.Stopwatch]::StartNew(); while ($w.ElapsedMilliseconds -lt 30000 -and $all.Count -eq 1 -and [int]$all[0].Pid -eq 0) { [Threading.Thread]::Sleep(50) }\n"
        "$seen = $all.Count -eq 1 -and [int]$all[0].Pid -gt 0 -and $null -ne $all[0].Process\n"
        "$alive = -not ($seen -and $all[0].Process.WaitForExit(10000))\n"
        "'R=' + [string]($null -eq $r) + '|MS=' + $ms + '|U=' + ($u -join ',') + '|SEEN=' + $seen + '|ALIVE=' + $alive\n"))
    f = dict(kv.split("=", 1) for kv in line.split("|"))
    assert f["R"] == "True" and f["SEEN"] == "True" and f["ALIVE"] == "False", line
    assert f["U"] == "start-overran", line
    assert int(f["MS"]) <= 2000 + 250, line


_R2_A3_PS = r"""
. 'HELPER'
$inv = [Globalization.CultureInfo]::InvariantCulture
# a local DST change: the day after it, the UTC floor (NotBefore - 1 day) falls on the local date TWO days before
$found = $null
for ($d = [datetime]::new(2026, 1, 2, 0, 15, 0, [DateTimeKind]::Local); $d.Year -eq 2026; $d = $d.AddDays(1)) {
    $nbU = $d.ToUniversalTime()
    if ($nbU.AddDays(-1).ToLocalTime().Date -lt $d.Date.AddDays(-1)) { $found = $nbU; break }
}
if ($null -eq $found) { 'SKIP no DST change in this zone'; return }
$startU = $found.AddDays(-1).AddMinutes(15)
$day = $startU.ToLocalTime()
$dir = [IO.Path]::Combine('ROOT', $day.ToString('yyyy', $inv), $day.ToString('MM', $inv), $day.ToString('dd', $inv))
$null = [IO.Directory]::CreateDirectory($dir)
$lines = [IO.File]::ReadAllLines('ROLLOUT')
$meta = $lines[0] | ConvertFrom-Json
$meta.payload.timestamp = $startU.ToString("yyyy-MM-dd'T'HH:mm:ss.fff'Z'", $inv)
$lines[0] = $meta | ConvertTo-Json -Compress -Depth 10
[IO.File]::WriteAllLines([IO.Path]::Combine($dir, 'rollout-x-SID.jsonl'), $lines)
$k = Find-CodexRolloutProviderEventKind -SessionId 'SID' -Root 'ROOT' -NotBefore $found
'KIND=' + [string]$k
"""


def test_nr1_r2_a3_a_rollout_inside_the_floor_across_a_dst_change_is_read(tmp_path):
    # r2 pass 1 A3: in a DST zone, the day after the change, the UTC floor's local date is two days before NotBefore's,
    # and the folder loop started one day before NotBefore's local date: the only eligible rollout was never read.
    sid = REAL_CODEX_CONTENT_FILTER_SID
    rollout = tmp_path / "r2-a3-rollout.jsonl"
    rollout.write_text(_content_filter_rollout(sid=sid)[1], encoding="utf-8", newline="")
    got = _nr1_pwsh(tmp_path, "r2-a3.ps1", _R2_A3_PS.replace("HELPER", str(REFUSAL_HELPER)).replace("ROOT", str(tmp_path / "s"))
                    .replace("ROLLOUT", str(rollout)).replace("SID", sid))
    if got.startswith("SKIP"):
        pytest.skip(got)
    assert got == "KIND=provider-content-filter", got


def test_nr1_r2_a4_a_key_in_another_spelling_or_twice_is_no_proof(tmp_path):
    # r2 pass 1 A4: the member reads are case-insensitive and ConvertFrom-Json keeps the last of two equal keys, so
    # {"CODEX_ERROR_INFO": "cyber_policy"} and {"codex_error_info": "usage_limit_exceeded", "codex_error_info":
    # "cyber_policy"} both proved provider-content-filter. Each key must appear once, in the writer's spelling.
    sid = REAL_CODEX_CONTENT_FILTER_SID
    nb = datetime.fromtimestamp(datetime.now(timezone.utc).timestamp() - 60, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    _, text = _content_filter_rollout(sid=sid)
    good_last = text.splitlines()[-1]
    variants = {
        "upper": good_last.replace('"codex_error_info"', '"CODEX_ERROR_INFO"'),
        "duplicate": good_last.replace('"codex_error_info": "cyber_policy"',
                                       '"codex_error_info": "usage_limit_exceeded", "codex_error_info": "cyber_policy"'),
        "type twice": good_last.replace('"type": "event_msg"', '"type": "x", "type": "event_msg"'),
        "Payload": good_last.replace('"payload":', '"Payload":'),
        "control": good_last,
    }
    for label, last in variants.items():
        assert label == "control" or last != good_last, label
        root = tmp_path / ("keys-" + label.replace(" ", "-"))
        _write_rollout(root, "".join(l + "\n" for l in text.splitlines()[:-1] + [last]), sid=sid)
        want = "KIND=provider-content-filter" if label == "control" else "KIND="
        assert _nr1_find(tmp_path, root, sid, nb) == want, label


# ---- NARROWED-1 r2, adversary pass on c998a5d6 (review-adversary-PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1-NARROWED-1-r2-c998a5d6) ----
def test_nr1_r2p2_a1_a_start_that_begins_after_the_deadline_launches_nothing(tmp_path):
    # pass 2 A1 (blocker): the queued start called Process.Start unconditionally when its worker began, even past the
    # deadline. The start re-reads the clock when it begins and launches nothing once the limit has passed.
    pid_file = tmp_path / "p2a1.pid"
    line = _nr1_pwsh(tmp_path, "p2-a1.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$psi = [Diagnostics.ProcessStartInfo]::new((Join-Path $PSHOME 'pwsh.exe'))\n"
        f"foreach ($a in @('-NoProfile', '-Command', \"[IO.File]::WriteAllText('{pid_file}', 'x')\")) {{ $psi.ArgumentList.Add($a) }}\n"
        "$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true\n"
        "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "$t = Start-LaneBoundedChildProcess -StartInfo $psi -Stopwatch $sw -UntilMs 0 -ErrorAction Stop\n"
        "$null = $t.Wait(10000)\n"
        "[Threading.Thread]::Sleep(3000)\n"
        f"$late = 'NULL=' + [string]($null -eq $t.Result) + '|LAUNCHED=' + (Test-Path '{pid_file}')\n"
        # control: the same start inside its limit launches
        "$t = Start-LaneBoundedChildProcess -StartInfo $psi -Stopwatch $sw -UntilMs 1e9 -ErrorAction Stop\n"
        "$null = $t.Wait(10000); $null = $t.Result.WaitForExit(10000)\n"
        f"$late + '|CONTROL=' + (Test-Path '{pid_file}')\n"))
    assert line == "NULL=True|LAUNCHED=False|CONTROL=True", line


def test_nr1_r2p2_a1_a_late_start_is_recorded_with_its_real_pid(tmp_path):
    # pass 2 A1: a start still running at the deadline was recorded as pid=0 with no handle. The entry now resolves the
    # child's pid (and keeps its handle) once the start returns.
    # r5 (hosted CI job 153444396386, R=True|N=0): the start was only ASSUMED to be still running when Wait(0) ran; a fast
    # runner finished Process.Start first and the call took the ordinary path. The start gate now holds Process.Start
    # until the call has returned, so the late path is taken every time; PRE proves the entry held pid 0 before the
    # release. The 600 s deadline keeps the start's own deadline check (real clock) out of reach of a slow pool thread.
    line = _nr1_pwsh(tmp_path, "p2-a1-pid.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = { param($realMs, $point) if ($point -ceq 'start-wait') { 1e9 } else { $realMs } }\n"
        "$gate = [Threading.ManualResetEventSlim]::new($false); $script:LANE_BOUNDED_CHILD_START_GATE = $gate\n"
        "$r = Invoke-LaneBoundedChild -Exe (Join-Path $PSHOME 'pwsh.exe') -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -StdinText '' -TimeoutMs 600000 3>$null\n"
        "$u = @($script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray())\n"
        "$pre = if ($u.Count -eq 1) { [int]$u[0].Pid } else { -1 }\n"
        "$gate.Set()\n"
        "$sw = [Diagnostics.Stopwatch]::StartNew(); while ($sw.ElapsedMilliseconds -lt 10000 -and $u.Count -eq 1 -and [int]$u[0].Pid -eq 0) { [Threading.Thread]::Sleep(100) }\n"
        "$pidNow = if ($u.Count -eq 1) { [int]$u[0].Pid } else { -1 }\n"
        "$owned = ($u.Count -eq 1) -and ($null -ne $u[0].Process)\n"
        "$dead = $owned -and $u[0].Process.WaitForExit(10000)\n"
        "'R=' + [string]($null -eq $r) + '|PRE=' + $pre + '|N=' + $u.Count + '|REASON=' + $(if ($u.Count) { $u[0].Reason }) + '|PID=' + [string]($pidNow -gt 0) + '|OWNED=' + $owned + '|DEAD=' + $dead\n"))
    assert line == "R=True|PRE=0|N=1|REASON=start-overran|PID=True|OWNED=True|DEAD=True", line


# r6 (sol r5 START-SWEEP-PROCESS-IDENTITY-1): "the owned child is gone" is judged by the child's identity (pid AND start time),
# never by a bare numeric pid that an unrelated process can reuse after the child exits.
_R6_PROC_ALIVE_PS = r"""
function Test-ProcessIdentityAlive {
    param([int]$ProcId, [long]$StartTicks)
    $gp = Get-Process -Id $ProcId -ErrorAction SilentlyContinue
    if ($null -eq $gp) { return $false }
    try { return ($gp.StartTime.Ticks -eq $StartTicks) } catch { return $false }
}
"""

_R5_START_SWEEP_PS = r"""
. 'HELPER'
# Time stands still at $script:fakeMs after the start: every clock read but 'start' returns it.
$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = { param($realMs, $point)
    if ($point -ceq 'start') { return $realMs }
    if ($point -ceq 'start-wait' -and $script:mode -ceq 'done') {
        $t = $startTask   # Invoke-LaneBoundedChild's local, by PowerShell's dynamic scope
        if ($null -eq $t) { throw 'no startTask in scope' }
        if (-not $t.Wait(30000) -or $null -eq $t.Result) { throw 'the start did not launch' }
        $script:seenPid = [int]$t.Result.Id
        $script:seenStart = [long]$t.Result.StartTime.Ticks
    }
    return $script:fakeMs }
$rows = foreach ($sv in @(SWEEP)) {
    foreach ($mode in @('held', 'done')) {
        $script:fakeMs = [double]$sv; $script:mode = $mode; $script:seenPid = 0; $script:seenStart = 0
        $script:LANE_BOUNDED_CHILD_UNCONFIRMED.Clear()
        $gate = [Threading.ManualResetEventSlim]::new($mode -cne 'held')
        $script:LANE_BOUNDED_CHILD_START_GATE = $gate
        $r = Invoke-LaneBoundedChild -Exe (Join-Path $PSHOME 'pwsh.exe') -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -StdinText '' -TimeoutMs 600000 3>$null
        $script:LANE_BOUNDED_CHILD_START_GATE = $null
        $late = @($script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray() | Where-Object { $_.Reason -ceq 'start-overran' })
        $pre = if ($late.Count -eq 1) { [int]$late[0].Pid } else { -1 }
        $gate.Set()
        $sw = [Diagnostics.Stopwatch]::StartNew(); while ($sw.ElapsedMilliseconds -lt 10000 -and $late.Count -eq 1 -and [int]$late[0].Pid -eq 0) { [Threading.Thread]::Sleep(50) }
        $childPid = if ($late.Count -eq 1) { [int]$late[0].Pid } else { $script:seenPid }
        $dead = $false
        if ($late.Count -eq 1 -and $null -ne $late[0].Process) { $dead = $late[0].Process.WaitForExit(10000) }
        elseif ($childPid -gt 0) {
            $sw = [Diagnostics.Stopwatch]::StartNew()
            # r6 (sol r5 START-SWEEP-PROCESS-IDENTITY-1): the owned child, not whatever process now holds its numeric PID
            while ($sw.ElapsedMilliseconds -lt 10000 -and (Test-ProcessIdentityAlive $childPid $script:seenStart)) { [Threading.Thread]::Sleep(50) }
            $dead = -not (Test-ProcessIdentityAlive $childPid $script:seenStart)
        }
        $reasons = @($script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray() | ForEach-Object { [string]$_.Reason } | Sort-Object) -join '+'
        '{0}:{1}=R{2},{3},PRE{4},PID{5},DEAD{6}' -f $sv, $mode, [int]($null -eq $r), $(if ($reasons) { $reasons } else { '-' }),
            $pre, [int]($childPid -gt 0), [int]$dead
    }
}
$rows -join ';'
"""


def test_nr1_r5_start_sweep_across_the_deadline_never_loses_the_child(tmp_path):
    # r5 TIMING_SWEEP (hosted CI job 153444396386): the clock reading after the start (every point but 'start') swept
    # across the 600 s deadline (100, 10, 1 and 0.5 ms before it; on it; 0.5 and 1 ms after it) and across the overrun
    # bound, deadline + 2000 ms grace + 250 ms slack (1 ms before it; on it; 0.5 and 1 ms after it; far past it), against
    # both extremes of the work inside the wait, Process.Start: HELD past the wait by the start gate (the slowest start),
    # or DONE before the wait runs (the fastest; the hook waits for the start task). Every row returns null and leaves no
    # live child. A held start is the one start-overran entry, pid 0 until the release and its real pid after it; a done
    # start is reaped by the call itself. Past the overrun bound, and only there, a deadline-overrun entry is added. The
    # fake clock and the gate decide each row, never the wall clock.
    sweep = ("599900", "599990", "599999", "599999.5", "600000", "600000.5", "600001",
             "602249", "602250", "602250.5", "602251", "1e9")
    got = _nr1_pwsh(tmp_path, "r5-sweep.ps1", (_R6_PROC_ALIVE_PS + _R5_START_SWEEP_PS).replace("HELPER", str(REFUSAL_HELPER))
                    .replace("SWEEP", ", ".join(f"'{s}'" for s in sweep)))
    want = {}
    for s in sweep:
        over = "deadline-overrun" if Fraction(s) > 600000 + 2000 + 250 else ""
        held = "+".join(x for x in (over, "start-overran") if x)
        want[f"{s}:held"] = f"R1,{held},PRE0,PID1,DEAD1"
        want[f"{s}:done"] = f"R1,{over or '-'},PRE-1,PID1,DEAD1"
    assert dict(r.split("=", 1) for r in got.split(";")) == want, got


def _codex_token_count_oracle(s):
    # exact oracle: s is a count codex prints iff it is str(n) or f"{n:,}" for the integer its ASCII digits spell
    digits = s.replace(",", "")
    if not re.fullmatch(r"[0-9]+", digits):
        return False
    n = int(digits)
    return s in (str(n), f"{n:,}")


def test_nr1_r5_a3_footer_count_matches_the_exact_oracle(tmp_path):
    # r5 adversary pass 9 A3: '^[0-9][0-9,]*$' took "1,,," as the codex footer count, so a malformed footer still made
    # the terminal block and started a rollout lookup child. Differential test: generated strings over digits and commas
    # (plus real counts and edge shapes) against the exact oracle above, both for the count check itself and end to end
    # through Get-LaneNoAnswerCandidateKinds on the real content-filter refusal with that footer.
    import random
    rng = random.Random(20261216)
    cases = ["113,715", "1,,,", "1,2", ",", "113715", "0", "01", "00", "1,0000", "1,000,", ",100", "1,000", "999",
             "1000", "12", "89,186", "-1", "1.5", "１２", "1 000", "1_000", "+12", "0,000", "1,000,000"]
    cases += [f"{n:,}" for n in (0, 7, 999, 1000, 12345, 113715, 10 ** 9 + 7)]
    cases += ["".join(rng.choice("0123456789,") for _ in range(rng.randint(1, 10))) for _ in range(400)]
    cases += [f"{rng.randint(0, 10 ** 12):,}" for _ in range(50)]
    cases = list(dict.fromkeys(cases))
    data = tmp_path / "a3-cases.json"
    refusal = REAL_CODEX_CONTENT_FILTER_LINE + "\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n"
    data.write_text(json.dumps({"refusal": refusal, "cases": cases}), encoding="utf-8")
    got = _nr1_pwsh(tmp_path, "a3.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        f"$d = Get-Content -Raw -Encoding utf8 '{data}' | ConvertFrom-Json\n"
        "$cases = @($d.cases); $refusal = [string]$d.refusal\n"
        "$out = foreach ($c in $cases) {\n"
        "  $k = @(Get-LaneNoAnswerCandidateKinds -Text ($refusal + $c + \"`n\") -Prompt '')\n"
        "  '{0}{1}' -f [int](Test-LaneCodexTokenCount -Text $c), [int]($k -ccontains 'provider-content-filter')\n"
        "}\n"
        "$out -join ','\n"))
    pairs = got.split(",")
    assert len(pairs) == len(cases), got
    for c, pair in zip(cases, pairs):
        want = "11" if _codex_token_count_oracle(c) else "00"
        assert pair == want, (c, pair)
    assert sum(_codex_token_count_oracle(c) for c in cases) >= 60   # both sides are well populated


# ---- NARROWED-1 r6, sol r5 (review-pr993-sol-r5-20261216T2129Z) ----
def test_nr1_r6_start_sweep_identity_a_reused_pid_is_not_the_owned_child(tmp_path):
    # START-SWEEP-PROCESS-IDENTITY-1: the done branch judged "gone" by Get-Process -Id <pid>, so an unrelated process that
    # reused the number after the child exited read as the child still alive (or, mirrored, a reused pid hid a real exit).
    line = _nr1_pwsh(tmp_path, "r6-identity.ps1", _R6_PROC_ALIVE_PS + (
        "$me = Get-Process -Id $PID\n"
        "$same = Test-ProcessIdentityAlive $PID $me.StartTime.Ticks\n"
        "$reused = Test-ProcessIdentityAlive $PID ($me.StartTime.Ticks - 10000000)\n"
        "$bare = $null -ne (Get-Process -Id $PID -ErrorAction SilentlyContinue)\n"
        "'SAME=' + $same + '|REUSED=' + $reused + '|BARE_PID_CHECK=' + $bare + '|GONE=' + (-not (Test-ProcessIdentityAlive 2147483000 0))\n"))
    assert line == "SAME=True|REUSED=False|BARE_PID_CHECK=True|GONE=True", line


def test_nr1_r6_h1_a_second_malformed_session_id_field_makes_the_header_ambiguous(tmp_path):
    # SESSION-HEADER-DUPLICATE-KEY-1: a valid id plus "session id: NOT-AN-ID" in the leading complete header was read as the
    # valid id (the malformed field was ignored). codex prints one such field, so the header is ambiguous: null.
    sid = REAL_CODEX_CONTENT_FILTER_SID
    base = _codex_0177_header("C:\\w", sid)
    bad = base.replace("session id: " + sid + "\n", "session id: " + sid + "\nsession id: NOT-AN-ID\n")
    bad2 = base.replace("session id: " + sid + "\n", "session id: NOT-AN-ID\nsession id: " + sid + "\n")
    bad3 = base.replace("session id: " + sid + "\n", "session id: " + sid + "\nsession id:x\n")
    cases = [base, bad, bad2, bad3]
    (tmp_path / "h1-cases.json").write_text(json.dumps(cases), encoding="utf-8")
    got = _nr1_pwsh(tmp_path, "r6-h1.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        f"$c = Get-Content -Raw -Encoding utf8 '{tmp_path / 'h1-cases.json'}' | ConvertFrom-Json -NoEnumerate\n"
        "($c | ForEach-Object { '[' + [string](Get-CodexStderrSessionId -Text ([string]$_)) + ']' }) -join ''\n"))
    assert got == f"[{sid}][][][]", got
    assert [_oracle_stderr_session_id(c) for c in cases] == [sid, None, None, None]


def test_nr1_r6_lr01_a_colonless_error_frame_is_no_terminal_proof(tmp_path):
    # LR-01/DC-03: the writer frames a provider error as "ERROR:". The terminal proof took "ERROR" + anything (the legacy
    # word-boundary frame), so a colonless line plus a canonical footer and a matching rollout booked refused/125.
    colonless = REAL_CODEX_CONTENT_FILTER_STDERR.replace("ERROR: ", "ERROR ")
    assert colonless != REAL_CODEX_CONTENT_FILTER_STDERR
    for label, text in (("canonical", REAL_CODEX_CONTENT_FILTER_STDERR), ("colonless", colonless)):
        want = label == "canonical"
        r = _classify(tmp_path, text, "codex", prompt="Review PR #880", answer="", provider_event="provider-content-filter")
        assert (r is not None and r["kind"] == "provider-content-filter") == want, (label, r)
        root = tmp_path / ("lr01-" + label)
        _write_rollout(root, _content_filter_rollout()[1])
        assert (_rollout_event_kind(tmp_path, text, root) == "provider-content-filter") == want, label
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", colonless, "Review PR #880", exit_code=1, receipt=True,
                                      rollout=_content_filter_rollout())
    assert w["refusal"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, w


def test_nr1_r6_p02_a_footer_is_judged_on_its_raw_text_before_any_blank_is_stripped(tmp_path):
    # P-02: Get-LaneBlankTrimmed (every Cf/Cc/Unicode-blank character) ran on the footer lines BEFORE the count and the
    # "tokens used" marker were validated, so U+0000 + "113,715" + U+200B read as the exact count. The footer lines accept
    # only the writer's text with ASCII space/tab around it. Differential test against an exact oracle, end to end through
    # Get-LaneNoAnswerCandidateKinds (the gate that decides whether a lookup child starts).
    import random
    rng = random.Random(20261217)
    pool = ["", "", "", " ", "\t", "\u0000", "\u200b", "\ufeff", "\u00a0", "\u2060", "\u200e", "\U000e0001"]
    counts = ["113,715", "12", "0", "1,000", "999", "1,,,", "01", "1,2", "113715", "1,000,000", "", "x"]
    marks = ["tokens used"] * 6 + ["Tokens used", "tokens  used", "tokens used."]
    cases = []
    for _ in range(1200):
        wrap = lambda s: s if rng.random() < 0.5 else ("".join(rng.choice(pool) for _ in range(rng.randint(0, 2))) + s
                                                      + "".join(rng.choice(pool) for _ in range(rng.randint(0, 2))))
        cases.append([wrap(rng.choice(marks)), wrap(rng.choice(counts))])
    cases += [["tokens used", "\u0000113,715\u200b"], ["tokens used", "113,715"], ["tokens used\u200b", "113,715"],
              [" tokens used\t", "\t113,715 "], ["\u200btokens used", "113,715"], ["tokens used", "113,715\u0000"]]
    cases = [list(x) for x in dict.fromkeys(tuple(c) for c in cases)]

    def oracle(mark, count):
        return mark.strip(" \t") == "tokens used" and _codex_token_count_oracle(count.strip(" \t"))

    data = tmp_path / "p02-cases.json"
    data.write_text(json.dumps({"refusal": REAL_CODEX_CONTENT_FILTER_LINE + "\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\n", "cases": cases}),
                    encoding="utf-8")
    got = _nr1_pwsh(tmp_path, "r6-p02.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        f"$d = Get-Content -Raw -Encoding utf8 '{data}' | ConvertFrom-Json\n"
        "$out = foreach ($c in @($d.cases)) {\n"
        "  $k = @(Get-LaneNoAnswerCandidateKinds -Text ([string]$d.refusal + [string]$c[0] + \"`n\" + [string]$c[1] + \"`n\") -Prompt '')\n"
        "  [int]($k -ccontains 'provider-content-filter')\n"
        "}\n"
        "$out -join ''\n"))
    assert len(got) == len(cases), (len(got), len(cases))
    bad = [(c, got[i]) for i, c in enumerate(cases) if int(got[i]) != int(oracle(*c))]
    assert not bad, bad[:5]
    assert sum(oracle(*c) for c in cases) >= 30 and sum(not oracle(*c) for c in cases) >= 100


def test_nr1_r6_t03_a_rollout_that_grows_during_the_read_is_incomplete_evidence(tmp_path):
    # T-03: Read-LaneFileEndLines sampled the length, then read the tail up to it; a line appended in between (a run that is
    # not over: task_started after task_complete) left the earlier task_complete as "the last line" and the kind was booked.
    sid, text = _content_filter_rollout()
    root = tmp_path / "t03-sessions"
    _write_rollout(root, text, sid=sid)
    nb = "(Get-Date).ToUniversalTime().AddMinutes(-1)"
    grow = ('$script:LANE_ROLLOUT_AFTER_LENGTH_HOOK = { param($path) '
            '[IO.File]::AppendAllText($path, \'{"type":"event_msg","payload":{"type":"task_started"}}\' + "`n") }\n')
    for label, hook, want in (("control", "", "KIND=provider-content-filter"), ("grows", grow, "KIND=")):
        line = _nr1_pwsh(tmp_path, f"t03-{label}.ps1", (
            f". '{REFUSAL_HELPER}'\n{hook}"
            f"$nb = {nb}\n"
            f"$k = Find-CodexRolloutProviderEventKind -SessionId '{sid}' -Root '{root}' -NotBefore $nb\n"
            "'KIND=' + [string]$k\n"))
        assert line == want, (label, line)
    # and the reader itself, on a bare file
    f = tmp_path / "t03.jsonl"
    f.write_text('{"a":1}\n{"b":2}\n', encoding="utf-8", newline="")
    line = _nr1_pwsh(tmp_path, "t03-reader.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_ROLLOUT_AFTER_LENGTH_HOOK = { param($path) [IO.File]::AppendAllText($path, '{\"c\":3}' + \"`n\") }\n"
        f"$e = Read-LaneFileEndLines -Path '{f}'\n"
        "'GROWN_READ=' + [string]($null -ne $e)\n"))
    assert line == "GROWN_READ=False", line


def test_nr1_r6_t03_an_incomplete_output_drain_never_proves_a_no_answer_kind(tmp_path):
    # T-03/DC-03: with the runner's stderr drain still open (a descendant holds the pipe) the captured text is a PREFIX of
    # the run's stderr. A prefix that happens to carry a header, the refusal line and a footer is not terminal evidence.
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880", exit_code=1,
                                      receipt=True, rollout=_content_filter_rollout())
    assert w["refusal"] is not None and w["state"] == "refused" and w["exit"] == 125, w   # control: a closed drain is read
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880", exit_code=1,
                                      receipt=True, rollout=_content_filter_rollout(), output_drain_timed_out=True)
    assert w["refusal"] is None and w["eventKind"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, w
    # the classifier itself, when a caller does hand it an event kind beside an incomplete capture
    assert _classify(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR, "codex", prompt="Review PR #880", answer="",
                     provider_event="provider-content-filter", output_incomplete=True) is None


_R6_STALE_GRANT_PS = r"""
. 'HELPER'
# The caller is descheduled between a wait's grant and its call: the first read of POINT reads 500 ms, every later read of
# POINT reads 20000 ms (past the 9000 ms deadline). A wait that renews its stale grant after the pause runs the full 8500 ms.
$script:seen = @{}
$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = { param($realMs, $point)
    $n = 1 + [int]$script:seen[$point]; $script:seen[$point] = $n
    if ($point -ceq 'POINT') { if ($n -eq 1) { return 500.0 } else { return 20000.0 } }
    return $realMs }
GATE_SETUP
$sw = [Diagnostics.Stopwatch]::StartNew()
$r = Invoke-LaneBoundedChild -Exe (Join-Path $PSHOME 'pwsh.exe') -ArgumentList @('-NoLogo', '-NoProfile', '-Command', 'Start-Sleep -Seconds 40') -StdinText ('x' * STDIN) -TimeoutMs 9000 3>$null
'R=' + [string]($null -eq $r) + '|MS=' + $sw.ElapsedMilliseconds
GATE_RELEASE
"""


def test_nr1_r6_tb01_a_wait_never_renews_its_grant_after_the_caller_pauses(tmp_path):
    # TB-01 (blocker 1): a 9000 ms call; the wait for start / stdin / exit is granted 8500 ms at t=500, the caller pauses to
    # t=4000. The old waits then ran the whole stale grant (8.5 s of real time); a re-read before every slice ends it.
    for point, stdin, gate in (("exit", 0, False), ("stdin", 1024 * 1024, False), ("start-wait", 0, True)):
        script = (_R6_STALE_GRANT_PS.replace("HELPER", str(REFUSAL_HELPER)).replace("POINT", point).replace("STDIN", str(stdin))
                  .replace("GATE_SETUP", "$gate = [Threading.ManualResetEventSlim]::new($false); $script:LANE_BOUNDED_CHILD_START_GATE = $gate" if gate else "")
                  .replace("GATE_RELEASE", "$script:LANE_BOUNDED_CHILD_START_GATE = $null; $gate.Set()" if gate else ""))
        line = _nr1_pwsh(tmp_path, f"r6-tb01-{point}.ps1", script)
        r, ms = line.split("|")
        assert r == "R=True", (point, line)
        assert int(ms[len("MS="):]) < 5000, (point, line)   # the stale grant alone is 8500 ms


_R6_SLICE_SWEEP_PS = r"""
. 'HELPER'
# Fake clock, no real sleeps. The deadline T; the grant is read at t0; a pause P hits the caller inside the first call
# (after the read, before the wait starts); the child never exits. Per row: calls, total ms handed out, the largest single
# wait, and the ms handed out by calls that START at or past the deadline (only the poll with 0 may).
$rows = foreach ($T in @(1000, 3000, 15000)) {
  foreach ($t0 in @(0, 500, ($T - 1), $T)) {
    foreach ($P in @(0, 1, 249, 250, 251, 1000, 2500, 4000, 1000000)) {
      $script:clk = [double]$t0; $script:calls = 0; $script:total = 0; $script:max = 0; $script:late = 0; $script:first = $true
      $left = { [int][Math]::Max(0, [Math]::Ceiling($T - $script:clk)) }
      $once = { param($w)
        $script:calls++
        if ($script:clk -ge $T -and -not $script:first) { $script:late += $w }
        if ($script:first) { $script:clk += $P; $script:first = $false }
        $script:total += $w; if ($w -gt $script:max) { $script:max = $w }
        $script:clk += $w
        return $false }
      $granted = & $left
      $null = Invoke-LaneSlicedWait -LeftMs $left -WaitOnce $once
      '{0},{1},{2},{3},{4},{5},{6},{7}' -f $T, $t0, $P, $granted, $script:calls, $script:total, $script:max, $script:late
    }
  }
}
$rows -join ';'
"""


def test_nr1_r6_tb01_sliced_wait_sweep_over_grant_pause_and_deadline(tmp_path):
    # TIMING_SWEEP r6: deadline T (1000, 3000, 15000) x the instant the grant is read (0, 500, T-1, T) x the caller's pause
    # inside the first call (0 .. 1e6 ms, both sides of the slice and of the deadline); the child never exits, so every wait
    # runs to its end. Fake clock. Invariants per row: no single wait longer than the slice; the total handed out never
    # exceeds the original grant; nothing but a 0 ms poll starts at or past the deadline after the first call; and the
    # number of calls grows linearly with the grant (scaling pin below), never with the pause.
    got = _nr1_pwsh(tmp_path, "r6-slice.ps1", _R6_SLICE_SWEEP_PS.replace("HELPER", str(REFUSAL_HELPER)))
    rows = [tuple(int(float(x)) for x in r.split(",")) for r in got.split(";")]
    assert len(rows) == 3 * 4 * 9, len(rows)
    slice_ms = 250
    for T, t0, P, granted, calls, total, mx, late in rows:
        assert mx <= slice_ms, (T, t0, P, mx)
        assert total <= granted, (T, t0, P, total, granted)
        assert late == 0, (T, t0, P, late)
        # the wait after the pause lasts at most one slice: calls beyond the first stop once the clock is past T
        assert calls <= -(-granted // slice_ms) + 2, (T, t0, P, calls, granted)
        if P >= granted and granted > 0:
            assert total <= slice_ms, (T, t0, P, total)   # a pause that spends the grant leaves at most one slice to run
    # scaling pin: with no pause, calls at grant n, 2n and 4n are linear (ceil(grant / slice)), not quadratic
    by = {T: c for T, t0, P, g, c, tot, mx, late in rows if P == 0 and t0 == 0}
    assert by == {1000: 4 + 1, 3000: 12 + 1, 15000: 60 + 1}, by   # ceil(grant / 250) slices plus the closing poll


_R6_LATE_START_PS = r"""
. 'HELPER'
$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = { param($realMs, $point) if ($point -ceq 'start-wait') { 1e9 } else { $realMs } }
UNCONFIRMED_BLOCK
$out = foreach ($fault in @('', 'Access is denied')) {
    $script:LANE_BOUNDED_CHILD_UNCONFIRMED.Clear()
    $script:LANE_BOUNDED_CHILD_LATE_KILL_FAULT_MESSAGE = $fault
    $gate = [Threading.ManualResetEventSlim]::new($false); $script:LANE_BOUNDED_CHILD_START_GATE = $gate
    $r = Invoke-LaneBoundedChild -Exe (Join-Path $PSHOME 'pwsh.exe') -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -StdinText '' -TimeoutMs 600000 3>$null
    $script:LANE_BOUNDED_CHILD_START_GATE = $null
    $e = @($script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray())[0]
    $pre = $null; UNCONFIRMED_ROWS_PRE
    $gate.Set()
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt 15000 -and [string]$e.LateKill -ceq 'pending') { [Threading.Thread]::Sleep(50) }
    $post = $null; UNCONFIRMED_ROWS_POST
    if ($null -ne $e.Process) { try { $e.Process.Kill($true) } catch { }; $null = $e.Process.WaitForExit(10000) }
    [pscustomobject]@{ fault = $fault; r = [string]($null -eq $r); pre = $pre; post = $post } | ConvertTo-Json -Compress -Depth 5
}
$out -join ';;'
"""


def test_nr1_r6_dc06_a_late_start_records_its_unresolved_outcome_identity_and_kill_error(tmp_path):
    # F-02/DC-06 (blocker 2): a start still pending at the receipt was recorded as pid 0 with the promise "the child is killed
    # when it does"; a start that resolved before the receipt lost its kill error to an empty catch. The entry now carries its
    # start state and the late kill's outcome; the receipt row copies both, and promises nothing about the kill.
    src = (COORD / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    m = re.search(r"(?ms)^# NARROWED-1-UNCONFIRMED-BEGIN\r?\n(.*?)^# NARROWED-1-UNCONFIRMED-END", src)
    assert m, "the receipt pre-read block is missing"
    block = m.group(1)
    script = (_R6_LATE_START_PS.replace("HELPER", str(REFUSAL_HELPER)).replace("UNCONFIRMED_BLOCK", "")
              .replace("UNCONFIRMED_ROWS_PRE", "\n" + block + "\n$pre = @($refusalLookupUnconfirmed)[0]\n")
              .replace("UNCONFIRMED_ROWS_POST", "\n" + block + "\n$post = @($refusalLookupUnconfirmed)[0]\n"))
    got = _nr1_pwsh(tmp_path, "r6-late.ps1", script)
    rows = [json.loads(x) for x in got.split(";;")]
    assert len(rows) == 2, got
    for row in rows:
        pre, post = row["pre"], row["post"]
        assert row["r"] == "True", row
        # pending: the identity is UNKNOWN, said so, and no kill is promised
        assert pre["reason"] == "start-overran" and pre["pid"] == 0, row
        assert pre["startState"] == "pending" and pre["lateKill"] == "pending", row
        assert "is killed when it does" not in pre["detail"], row
        # resolved before the receipt: the real pid, and what the kill call did
        assert post["startState"] == "resolved" and post["pid"] > 0, row
        want = "error: Access is denied" if row["fault"] else "returned"
        assert post["lateKill"] == want, row


# ---- NARROWED-1 r6, adversary pass on 4ca971b8 (review-adversary-PROVIDER-REFUSAL-CONTENT-FILTER-KIND-1-r6-4ca971b8) ----
def test_nr1_r6_adv_a1_the_grace_reads_the_callers_clock_so_a_pause_inside_cleanup_cannot_renew_it(tmp_path):
    # A1 (blocker): Stop-LaneBoundedChild banked a share from the caller's clock, then started its OWN stopwatch; a caller
    # suspended between the two spent the banked share again from the new stopwatch (past the caller's bound). Every grace read
    # now also takes what is left of the caller's bound. (a) the read itself; (b) end to end, a 1800 ms pause at the resume
    # point of a 2500 ms bound, both kills denied, the child alive: the call ends at the bound, not 2000 ms after the pause.
    line = _nr1_pwsh(tmp_path, "r6-a1-read.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$g = [Diagnostics.Stopwatch]::StartNew(); $c = [Diagnostics.Stopwatch]::StartNew(); [Threading.Thread]::Sleep(300)\n"
        "$capped = Get-LaneGraceLeftMs -Stopwatch $g -BudgetMs 2000 -Point 'x' -Clock $c -BoundMs 500\n"
        "$spent = Get-LaneGraceLeftMs -Stopwatch $g -BudgetMs 2000 -Point 'x' -Clock $c -BoundMs 100\n"
        "$free = Get-LaneGraceLeftMs -Stopwatch $g -BudgetMs 2000 -Point 'x'\n"
        "'CAPPED=' + [string](($capped -gt 0) -and ($capped -le 200)) + '|SPENT=' + $spent + '|FREE=' + [string]($free -gt 1500)\n"))
    assert line == "CAPPED=True|SPENT=0|FREE=True", line
    line = _nr1_pwsh(tmp_path, "r6-a1-pause.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_BOUNDED_CHILD_KILL_HOOK = { param($proc, $tree) throw 'Access is denied' }\n"
        "$script:LANE_BOUNDED_CHILD_AFTER_ENTRY_HOOK = { [Threading.Thread]::Sleep(1800) }\n"
        "$psi = [Diagnostics.ProcessStartInfo]::new((Join-Path $PSHOME 'pwsh.exe'))\n"
        "foreach ($a in @('-NoProfile', '-Command', 'Start-Sleep 60')) { $psi.ArgumentList.Add($a) }\n"
        "$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true\n"
        "$p = [Diagnostics.Process]::Start($psi)\n"
        "$clock = [Diagnostics.Stopwatch]::StartNew()\n"
        "$ok = Stop-LaneBoundedChild -Process $p -Context 'r6-a1' -Clock $clock -BoundMs 2500 3>$null\n"
        "$ms = $clock.ElapsedMilliseconds\n"
        "$script:LANE_BOUNDED_CHILD_KILL_HOOK = $null; try { $p.Kill($true) } catch { }\n"
        "'OK=' + $ok + '|WITHIN=' + [string]($ms -lt 3200) + '|MS=' + $ms\n"))
    assert line.startswith("OK=False|WITHIN=True|"), line


def test_nr1_r6_adv_a2_a_stdin_write_that_completes_after_the_deadline_is_not_delivered_in_time(tmp_path):
    # A2: the check that let the write start and the write were two steps; a write that completed after the deadline read
    # as delivered, and the child's answer was waited for. The completed write is checked against the deadline too.
    late = "{ param($realMs, $point) if ($point -ceq 'stdin-done') { 1e9 } else { $realMs } }"
    r, ms = _nr1_bounded(tmp_path, "r6-a2", ["-NoLogo", "-NoProfile", "-Command", "[Console]::Out.Write('ok')"], 1, 20000, late)
    assert r is None, (r, ms)
    r, ms = _nr1_bounded(tmp_path, "r6-a2-ctl", ["-NoLogo", "-NoProfile", "-Command", "[Console]::Out.Write('ok')"], 1, 20000,
                         "{ param($realMs, $point) $realMs }")
    assert r == "ok", (r, ms)


def _rollout_with_first_line(sid, mutate):
    sid, text = _content_filter_rollout()
    lines = text.splitlines()
    first = json.loads(lines[0])
    mutate(first)
    return sid, "".join(l + "\n" for l in [json.dumps(first)] + lines[1:])


def test_nr1_r6_adv_a3_only_a_json_string_of_the_iso_shape_names_the_session_start(tmp_path):
    # A3: ConvertFrom-Json turns "/Date(ms)/", "...T24:00:00Z" and a "+0000" offset into DateTime values, which skipped the
    # exact-shape parse. The line's timestamp is read as the JSON string and parsed by shape only.
    now = datetime.now(timezone.utc)
    iso = now.strftime("%Y-%m-%dT%H:%M:%S.") + f"{now.microsecond // 1000:03d}Z"
    cases = [("control", iso, "provider-content-filter"),
             ("ms-date", f"/Date({int(now.timestamp() * 1000)})/", None),
             ("hour-24", now.strftime("%Y-%m-%dT24:00:00Z"), None),
             ("number", int(now.timestamp()), None)]
    # ("+0000" is a valid ISO 8601 basic offset naming the right instant: the shape parse accepts it, as it always did)
    for label, value, want in cases:
        sid, text = _rollout_with_first_line(REAL_CODEX_CONTENT_FILTER_SID, lambda m, v=value: m["payload"].__setitem__("timestamp", v))
        root = tmp_path / ("a3-" + label)
        _write_rollout(root, text, sid=sid)
        assert _rollout_event_kind(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR, root) == want, label


def test_nr1_r6_adv_a4_an_invalid_utf8_byte_in_the_rollout_is_no_evidence(tmp_path):
    # A4: Encoding.UTF8.GetString replaced a raw 0xFF with U+FFFD, so a line with a malformed byte was well-formed JSON and
    # proved the kind. Both ends of the file are decoded strictly now.
    sid, text = _content_filter_rollout()
    day = datetime.now()
    for label, needle in (("control", None), ("terminal-line", b"This content"), ("first-line", b'"session_id": "')):
        raw = text.encode("utf-8")
        if needle is not None:
            at = raw.index(needle) + (len(needle) if needle.endswith(b'"') else 4)
            raw = raw[:at] + b"\xff" + raw[at:]
        d = tmp_path / ("a4-" + label) / day.strftime("%Y") / day.strftime("%m") / day.strftime("%d")
        d.mkdir(parents=True)
        (d / f"rollout-{day.strftime('%Y-%m-%dT%H-%M-%S')}-{sid}.jsonl").write_bytes(raw)
        want = "provider-content-filter" if label == "control" else None
        assert _rollout_event_kind(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR, tmp_path / ("a4-" + label)) == want, label


def test_nr1_r6_adv_a5_a_faulted_or_lossy_output_drain_is_incomplete_evidence(tmp_path):
    # A5: a faulted copy task is IsCompleted, so the drain called it a clean EOF; a stream with an invalid byte was decoded
    # with replacement characters unflagged. The drain now reports both, and the runner treats either as incomplete evidence.
    src = (COORD / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    m = re.search(r"(?ms)^function Complete-BoundedOutputDrain \{.*?^\}\r?\n", src)
    assert m, "Complete-BoundedOutputDrain is missing"
    assert "$outputEvidenceIncomplete = [bool]($outputDrainTimedOut -or $drain.faulted -or $drain.lossy)" in src
    line = _nr1_pwsh(tmp_path, "r6-a5.ps1", (
        m.group(0) + "\n"
        "function Run($errTask, $errBytes) {\n"
        "  $ob = [IO.MemoryStream]::new(); $eb = [IO.MemoryStream]::new($errBytes, 0, $errBytes.Length)\n"
        "  $ot = [Threading.Tasks.Task]::CompletedTask\n"
        "  $d = Complete-BoundedOutputDrain -OutTask $ot -ErrTask $errTask -OutBuf $ob -ErrBuf $eb -OutStream $ob -ErrStream $eb -GraceMs 200\n"
        "  '{0}/{1}/{2}' -f [int]$d.faulted, [int]$d.lossy, [int]$d.timedOut }\n"
        "$ok = [Text.Encoding]::ASCII.GetBytes('plain')\n"
        "$clean = Run ([Threading.Tasks.Task]::CompletedTask) $ok\n"
        "$bad = Run ([Threading.Tasks.Task]::FromException([IO.IOException]::new('pipe read failed'))) $ok\n"
        "$lossy = Run ([Threading.Tasks.Task]::CompletedTask) ([byte[]](0x61, 0xFF, 0x62))\n"
        "$clean + '|' + $bad + '|' + $lossy\n"))
    assert line == "0/0/0|1/0/0|0/1/0", line


def test_nr1_r6_adv_a6_the_receipt_row_is_one_observation_of_the_late_start(tmp_path):
    # A6: pid, startState and lateKill were read by three getters, so a start that resolved between two reads left pid 0
    # beside startState resolved. Snapshot is one read; sampled across the release of a held start, pid > 0 iff resolved.
    line = _nr1_pwsh(tmp_path, "r6-a6.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = { param($realMs, $point) if ($point -ceq 'start-wait') { 1e9 } else { $realMs } }\n"
        "$gate = [Threading.ManualResetEventSlim]::new($false); $script:LANE_BOUNDED_CHILD_START_GATE = $gate\n"
        "$r = Invoke-LaneBoundedChild -Exe (Join-Path $PSHOME 'pwsh.exe') -ArgumentList @('-NoProfile', '-Command', 'Start-Sleep 60') -StdinText '' -TimeoutMs 600000 3>$null\n"
        "$script:LANE_BOUNDED_CHILD_START_GATE = $null\n"
        "$e = @($script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray())[0]\n"
        "$pre = $e.Snapshot\n"
        "$gate.Set()\n"
        "$bad = 0; $n = 0; $sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "do { $s = $e.Snapshot; $n++; if (($s.pid -gt 0) -ne ($s.startState -ceq 'resolved')) { $bad++ } } while ($sw.ElapsedMilliseconds -lt 10000 -and $s.lateKill -ceq 'pending')\n"
        "$post = $e.Snapshot\n"
        "if ($null -ne $e.Process) { try { $e.Process.Kill($true) } catch { } }\n"
        "'PRE=' + $pre.pid + '/' + $pre.startState + '/' + $pre.lateKill + '|POST=' + [string]($post.pid -gt 0) + '/' + $post.startState + '/' + $post.lateKill + '|INCONSISTENT=' + $bad\n"))
    assert line == "PRE=0/pending/pending|POST=True/resolved/returned|INCONSISTENT=0", line


def test_nr1_r6_adv_a7_a_wall_clock_stepped_forward_never_widens_the_day_window(tmp_path):
    # A7: the lookup's last day was the LIVE date, so a wall clock stepped a year ahead walked the lookup over unrelated
    # calendar days, where one unreadable folder voided a correct rollout. The window is NotBefore's day -2 .. +3 whatever the
    # live clock says. Here NotBefore is 6 days back and a junction (a reparse point: the lookup refuses to follow one) sits in
    # the day folder 4 days after it, outside the window.
    from datetime import timedelta
    started = datetime.now(timezone.utc) - timedelta(days=6)
    sid, text = _content_filter_rollout(started=started)
    root = tmp_path / "a7-sessions"
    local = started.astimezone()
    day = root / local.strftime("%Y") / local.strftime("%m") / local.strftime("%d")
    day.mkdir(parents=True)
    (day / f"rollout-{local.strftime('%Y-%m-%dT%H-%M-%S')}-{sid}.jsonl").write_text(text, encoding="utf-8", newline="")
    far = (local + timedelta(days=4))
    link = root / far.strftime("%Y") / far.strftime("%m") / far.strftime("%d")
    link.parent.mkdir(parents=True, exist_ok=True)
    target = tmp_path / "a7-target"
    target.mkdir()
    made = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)], capture_output=True, text=True)
    assert made.returncode == 0, made.stdout + made.stderr
    nb = "(Get-Date).ToUniversalTime().AddDays(-6).AddMinutes(-1)"
    assert _rollout_event_kind(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR, root, not_before=nb) == "provider-content-filter"


def test_nr1_r6_h2_a_descendant_holding_only_stderr_is_reported_not_ignored(tmp_path):
    # ROLLOUT-CHILD-STDERR-EOF-1: the root exits 0 with exactly the stdout the lookup expects, while a descendant it started
    # still holds the stderr pipe (stdout is the descendant's own pipe). The stderr drain was discarded, so the call
    # returned the kind with a live descendant behind it; a held stderr is now the same unconfirmed null as a held stdout.
    # Windows hands EVERY inheritable handle to a child, so the root first makes its own stdout handle non-inheritable;
    # the descendant then holds the root's stderr (and stdin) pipe only, and its stdout is a pipe of its own.
    root = tmp_path / "r6-h2-root.ps1"
    root.write_text(
        "Add-Type -Namespace N -Name W -MemberDefinition @'\n"
        '[DllImport("kernel32.dll")] public static extern System.IntPtr GetStdHandle(int n);\n'
        '[DllImport("kernel32.dll")] public static extern bool SetHandleInformation(System.IntPtr h, int mask, int flags);\n'
        "'@\n"
        "[void][N.W]::SetHandleInformation([N.W]::GetStdHandle(-11), 1, 0)\n"
        "$psi = [Diagnostics.ProcessStartInfo]::new((Join-Path $PSHOME 'pwsh.exe'))\n"
        "foreach ($a in @('-NoProfile', '-Command', 'Start-Sleep 10')) { $psi.ArgumentList.Add($a) }\n"
        "$psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true; $psi.CreateNoWindow = $true\n"
        "$null = [Diagnostics.Process]::Start($psi)\n"
        "[Console]::Out.Write('ok')\n", encoding="utf-8")
    r, ms = _nr1_bounded(tmp_path, "r6-h2", ["-NoLogo", "-NoProfile", "-File", str(root)], 1, 20000,
                         "{ param($realMs, $point) $realMs }")
    assert r is None, (r, ms)
    # control: the same root without the descendant returns its stdout
    r, ms = _nr1_bounded(tmp_path, "r6-h2-ctl", ["-NoLogo", "-NoProfile", "-Command", "[Console]::Out.Write('ok')"], 1, 20000,
                         "{ param($realMs, $point) $realMs }")
    assert r == "ok", (r, ms)


def test_nr1_r2p2_a2_cleanup_reads_the_callers_clock_on_entry(tmp_path):
    # pass 2 A2: the caller computed a duration, then could be descheduled before Stop started its own fresh clock. Stop
    # now reads the caller's clock itself: 2100 ms already spent of a 2400 ms bound leaves ~300 ms, not a fresh grace.
    line = _nr1_pwsh(tmp_path, "p2-a2.ps1", (
        f". '{REFUSAL_HELPER}'\n"
        "$script:LANE_BOUNDED_CHILD_KILL_HOOK = { param($proc, $tree) throw 'Access is denied' }\n"
        "$p = [Diagnostics.Process]::Start((Join-Path $PSHOME 'pwsh.exe'), '-NoProfile -Command Start-Sleep 60')\n"
        "$clock = [Diagnostics.Stopwatch]::StartNew()\n"
        "[Threading.Thread]::Sleep(2100)\n"
        "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
        "$ok = Stop-LaneBoundedChild -Process $p -Context 'test' -Clock $clock -BoundMs 2400 3>$null\n"
        "$ms = $sw.ElapsedMilliseconds\n"
        "try { $p.Kill($true) } catch { }\n"
        "'OK=' + $ok + '|MS=' + $ms\n"))
    ok, ms = line.split("|")
    assert ok == "OK=False" and int(ms[len("MS="):]) <= 300 + 250, line


def test_nr1_r2p2_a3_a_clock_stepped_back_still_reads_notbefores_own_day(tmp_path):
    # pass 2 A3: the last folder was the LIVE clock's date + 1; a clock stepped back about a day made it end before the
    # day the run (NotBefore) started in, so the genuine rollout was never read. NotBefore three days ahead of the clock
    # models that step.
    sid = REAL_CODEX_CONTENT_FILTER_SID
    ahead = datetime.now(timezone.utc).timestamp() + 3 * 86400
    nb_dt = datetime.fromtimestamp(ahead, timezone.utc)
    start = datetime.fromtimestamp(ahead + 60, timezone.utc)
    local = datetime.fromtimestamp(ahead + 60)
    root = tmp_path / "ahead"
    day = root / local.strftime("%Y") / local.strftime("%m") / local.strftime("%d")
    day.mkdir(parents=True)
    (day / f"rollout-x-{sid}.jsonl").write_text(_content_filter_rollout(sid=sid, started=start)[1], encoding="utf-8", newline="")
    assert _nr1_find(tmp_path, root, sid, nb_dt.strftime("%Y-%m-%dT%H:%M:%SZ")) == "KIND=provider-content-filter"


def test_nr1_r2p2_a4_a_terminal_event_without_last_agent_message_is_no_proof(tmp_path):
    # pass 2 A4: a missing last_agent_message read as null (no StrictMode), so an incomplete event proved the kind
    sid = REAL_CODEX_CONTENT_FILTER_SID
    nb = datetime.fromtimestamp(datetime.now(timezone.utc).timestamp() - 60, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    _, text = _content_filter_rollout(sid=sid)
    rows = [json.loads(r) for r in text.splitlines()]
    del rows[-1]["payload"]["last_agent_message"]
    root = tmp_path / "no-lam"
    _write_rollout(root, "".join(json.dumps(r) + "\n" for r in rows), sid=sid)
    assert _nr1_find(tmp_path, root, sid, nb) == "KIND="
    # control: the same rollout with the key present (null) proves it
    root2 = tmp_path / "lam"
    _write_rollout(root2, text, sid=sid)
    assert _nr1_find(tmp_path, root2, sid, nb) == "KIND=provider-content-filter"


def test_nr1_r2p2_a5_a_last_line_exactly_filling_the_window_is_complete(tmp_path):
    # pass 2 A5: a last line (with its LF) exactly the window's size starts at the window's first byte; the LF before it
    # lies just outside the window, so it was taken for a cut line. One byte shorter was accepted.
    cap = 64
    rows = []
    for extra in (0, -1):
        last = '{"k":"' + "x" * (cap - 9 + extra) + '"}'
        assert len(last) + 1 == cap + extra
        path = tmp_path / f"a5-{extra}.jsonl"
        path.write_text('{"first":1}\n{"mid":2}\n' + last + "\n", encoding="utf-8", newline="")
        rows.append(_nr1_pwsh(tmp_path, f"a5-{extra}.ps1", (
            f". '{REFUSAL_HELPER}'\n$e = Read-LaneFileEndLines -Path '{path}' -Cap {cap}\n"
            "'LAST=' + $(if ($null -eq $e) { '<null>' } else { $e.last.Length })\n")))
    assert rows == [f"LAST={cap - 1}", f"LAST={cap - 2}"], rows
    # a line that really is cut (one byte longer than the window) is still refused
    path = tmp_path / "a5-cut.jsonl"
    path.write_text('{"first":1}\n{"mid":2}\n{"k":"' + "x" * (cap - 8) + '"}\n', encoding="utf-8", newline="")
    assert _nr1_pwsh(tmp_path, "a5-cut.ps1", (f". '{REFUSAL_HELPER}'\n$e = Read-LaneFileEndLines -Path '{path}' -Cap {cap}\n"
                                              "'NULL=' + [string]($null -eq $e)\n")) == "NULL=True"


def test_nr1_r2p2_a6_a_runner_failure_never_reads_the_provider_event():
    # pass 2 A6: a runner failure already decided (an unverifiable image snapshot sets $failure before classification)
    # was overwritten by a provider-event refusal (exit 125 beside a failed receipt). The rollout is read only while no
    # runner failure is set. Source pin: the wiring line gates the lookup on $failure.
    src = (COORD / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    line = [l for l in src.splitlines() if l.startswith("$providerEventKind = if ")]
    assert len(line) == 1 and "-not $timedOut -and -not $failure" in line[0], line
    # r6 (sol r5 T-03): and on an output drain that reached EOF; the classifier is told the same
    assert "-not $outputEvidenceIncomplete" in line[0], line
    assert "-OutputIncomplete:$outputEvidenceIncomplete" in src


def test_nr1_r3_a3_a_runner_outcome_decided_after_the_lookup_outranks_the_provider_event(tmp_path):
    # r2 pass on 8753278e A3 (blocker, introduced) and pass on e1ec1c42 A1 (major, introduced): the runner's own outcome can
    # be decided AFTER the provider-event lookup ran -- an uncertain image-hold release (the finally types it as a failure),
    # a throw in the answer fallback write (the catch sets $failure), or a TimeoutException (the catch sets $timedOut). The
    # receipt then says failed/timed out while the refusal propagated 125. Base kept the child's exit for this fixture.
    stderr, prompt = REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880"
    rows = (
        # label, pre_lookup, post_lookup, expected state, expected exit
        ("uncertain image release", "$imageHoldRelease = 'uncertain:job-wait-timeout'\n",
         "$failure = 'image-hold-uncertain:job-wait-timeout: the image readers are not known to be gone'\n", "failed", 1),
        ("fallback write throws", "",
         "$failure = 'The process cannot access the file because it is being used by another process.'\n", "failed", 1),
        ("timeout after the lookup", "", "$timedOut = $true; $exitCode = -1; $failure = $null\n", "ended-incomplete", 124),
    )
    for label, pre, post, state, code in rows:
        w = _run_invoke_lane_codex_wiring(tmp_path, None, "", stderr, prompt, exit_code=1, receipt=True,
                                          rollout=_content_filter_rollout(), pre_lookup=pre, post_lookup=post)
        assert w["refusal"] is None and w["state"] == state and w["exit"] == code, (label, w)
    # an uncertain image release is decided BEFORE the lookup, so the provider event is never read at all
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", stderr, prompt, exit_code=1, receipt=True,
                                      rollout=_content_filter_rollout(),
                                      pre_lookup="$imageHoldRelease = 'uncertain:job-wait-timeout'\n")
    assert w["eventKind"] is None and w["refusal"] is None, w
    # control: a released hold and no runner failure still books the provider event as refused / 125
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", stderr, prompt, exit_code=1, receipt=True,
                                      rollout=_content_filter_rollout(), pre_lookup="$imageHoldRelease = 'released'\n")
    assert w["eventKind"] == "provider-content-filter" and w["state"] == "refused" and w["exit"] == 125, w


def test_content_filter_r5b_a2_only_codexs_own_leading_header_names_this_runs_session(tmp_path):
    # adversary r5 pass 12 A2 (major, introduced), its EXACT input: tool output that prints "--------", an id line and a second
    # "--------" AFTER the prompt echo and an exec marker. The pair is closed, but it is not codex's own header, so the id
    # is never read and the unrelated recent cyber_policy rollout is never consulted: ended-incomplete / 1, not refused / 125.
    other = REAL_CODEX_CONTENT_FILTER_SID
    forged = ("user\nReview PR #880\nexec\npwsh -Command Get-Content old.err.txt\n--------\nsession id: " + other +
              "\n--------\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n113,715\n")
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", forged, "Review PR #880", exit_code=1, receipt=True,
                                      rollout=_content_filter_rollout())
    assert w["refusal"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, w
    root = tmp_path / "sessions-r5b"
    _write_rollout(root, _content_filter_rollout()[1])
    assert _rollout_event_kind(tmp_path, forged, root) is None
    # the same class through the lookup: a closed pair whose closing rule is not followed by the prompt echo, a pair that
    # opens late, and a pair holding a line that is not a "key: value" line
    for label, text in (("no prompt echo", "OpenAI Codex v0.168.0\n--------\nsession id: " + other + "\n--------\nERROR: x\n"),
                        ("opens late", "a\nb\nc\nd\n--------\nsession id: " + other + "\n--------\nuser\nReview PR #880\n"),
                        ("not key lines", "--------\nsession id: " + other + "\nsome tool output\n--------\nuser\nReview PR #880\n")):
        assert _rollout_event_kind(tmp_path, text, root) is None, label
    # control: codex's real header (verbatim shape) is still read, LF and CRLF
    assert _rollout_event_kind(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR, root) == "provider-content-filter"
    assert _rollout_event_kind(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR.replace("\n", "\r\n"), root) == "provider-content-filter"


# ---- r9, review pass r8b on c35f86d6 (sol, A1 to A5, A7, A8) ----
_R9_TERMINAL_EVENT = (b'{"type":"event_msg","payload":{"type":"task_complete","last_agent_message":null,'
                      b'"error":{"codex_error_info":"cyber_policy"}}}\n')


def _r9_window_rollout(timestamp, bad=b"\xff"):
    # A1's literal file: the last 1048576 bytes are one complete line holding `bad`, then the terminal event; the byte before
    # that window is the LF of the "{}" line.
    head = json.dumps({"type": "session_meta", "payload": {"id": REAL_CODEX_CONTENT_FILTER_SID, "timestamp": timestamp}})
    window = b'{"x":"' + bad + b" " * 1048440 + b'"}\n' + _R9_TERMINAL_EVENT
    assert len(_R9_TERMINAL_EVENT) == 126 and len(window) == 1048576, (len(_R9_TERMINAL_EVENT), len(window))
    return head.encode("ascii") + b"\n{}\n" + window


def test_nr1_r9_a1_a_complete_line_at_the_window_edge_is_decoded_strictly(tmp_path):
    # A1: the byte before the window was read only when the LAST line was the window's first, so a complete first line of the
    # window was skipped as if it were cut, and its raw 0xFF passed. The literal file, through the lookup and the wiring.
    started = datetime(2026, 12, 23, 12, 0, 0, tzinfo=timezone.utc)
    day = started.astimezone()
    nb = "[datetime]::Parse('2026-12-23T12:00:00Z').ToUniversalTime()"
    for label, bad, want in (("control", b" ", "provider-content-filter"), ("literal", b"\xff", None)):
        d = tmp_path / ("r9-a1-" + label) / day.strftime("%Y") / day.strftime("%m") / day.strftime("%d")
        d.mkdir(parents=True)
        (d / f"rollout-x-{REAL_CODEX_CONTENT_FILTER_SID}.jsonl").write_bytes(_r9_window_rollout("2026-12-23T12:00:00Z", bad))
        got = _rollout_event_kind(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR, tmp_path / ("r9-a1-" + label), not_before=nb)
        assert got == want, (label, got)
    now = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    for bad, state, code in ((b" ", "refused", 125), (b"\xff", "ended-incomplete", 1)):
        w = _run_invoke_lane_codex_wiring(tmp_path, None, "", REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880", exit_code=1,
                                          receipt=True, rollout=(REAL_CODEX_CONTENT_FILTER_SID, _r9_window_rollout(now, bad)))
        assert w["state"] == state and w["exit"] == code, (bad, w)


def _r9_end_lines_oracle(data, cap):
    # exact oracle for Read-LaneFileEndLines: (first, last) or None (null and a throw are both "no evidence" to the lookup).
    # A complete line is one whose first byte is the file's first byte or follows an LF; every complete line that starts in
    # the tail window is decoded strictly, and only a line that starts before the window is skipped.
    nl = data.find(b"\n", 0, cap)
    if nl < 0:
        return None
    start = max(nl + 1, len(data) - cap)
    if start >= len(data):
        return None
    if data[start - 1:start] != b"\n":
        cut = data.find(b"\n", start)
        if cut < 0:
            return None
        start = cut + 1
    try:
        first, tail = data[:nl].decode("utf-8", "strict"), data[start:].decode("utf-8", "strict")
    except UnicodeDecodeError:
        return None
    lines = [l for l in re.split("\r?\n", tail) if l.strip()]
    return (first.rstrip("\r"), lines[-1]) if lines else None


def test_nr1_r9_a1_the_tail_reader_matches_the_exact_oracle(tmp_path):
    # A1, differential: generated files (valid and invalid bytes, multi-byte characters, LF and CRLF, blank lines) against the
    # oracle above, with a 48-byte window so its first byte falls on a line start, inside a line and inside a character.
    import base64
    import random
    rng = random.Random(20261228)
    cap = 48
    named = {
        "window starts on a line, bad byte in it": b'{"h":1}\n{}\n' + b'{"x":"\xff' + b" " * 26 + b'"}\n' + b'{"t":"end"}\n',
        "window starts inside a character": b'{"h":1}\n{"p":"' + "\u5b9f".encode() * 6 + b'"}\n' + b'{"q":"' + b"y" * 22 + b'"}\n' + b'{"t":"end"}\n',
        "file shorter than the window": b'{"h":1}\n{"x":"ok"}\n{"t":"end"}\n',
        "file shorter than the window, bad byte": b'{"h":1}\n{"x":"\xff"}\n{"t":"end"}\n',
        "bad byte only in the cut line": b'{"h":1}\n{"p":"\xff' + b"z" * 60 + b'"}\n' + b'{"t":"end"}\n',
    }
    pieces = [b"a", b"{}", b" ", b"xyz", "\u00e9".encode(), "\u5b9f".encode(), "\U0001F600".encode(), b"0123456789"]
    cases = list(named.values())
    assert cases[0][-cap - 1:-cap] == b"\n" and cases[1][-cap] & 0xC0 == 0x80 and max(len(cases[2]), len(cases[3])) < cap
    for _ in range(900):
        rows = [b"".join(rng.choice(pieces) for _ in range(rng.randint(0, 7))) for _ in range(rng.randint(1, 7))]
        if rng.random() < 0.4:
            k = rng.randrange(len(rows))
            at = rng.randint(0, len(rows[k]))
            rows[k] = rows[k][:at] + rng.choice([b"\xff", b"\xe5\xae", b"\x80"]) + rows[k][at:]
        cases.append(b"".join(r + rng.choice([b"\n", b"\n", b"\r\n"]) for r in rows) + (b"tail" if rng.random() < 0.2 else b""))
    edge = [c for c in cases if len(c) > cap and c[len(c) - cap - 1:len(c) - cap] == b"\n" and c.find(b"\n") + 1 < len(c) - cap]
    inside = [c for c in cases if len(c) > cap and c[len(c) - cap] & 0xC0 == 0x80]
    assert len(edge) >= 20 and len(inside) >= 20, (len(edge), len(inside))
    data = tmp_path / "r9-a1-cases.txt"
    data.write_text("\n".join(base64.b64encode(c).decode() for c in cases), encoding="ascii")
    got = json.loads(_nr1_pwsh(tmp_path, "r9-a1.ps1", (
        f". '{REFUSAL_HELPER}'\n$f = '{tmp_path / 'r9-a1-one.bin'}'\n"
        "$b = { param($s) [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes([string]$s)) }\n"
        f"$o = foreach ($c in [IO.File]::ReadAllLines('{data}')) {{\n"
        "  [IO.File]::WriteAllBytes($f, [Convert]::FromBase64String($c))\n"
        f"  $e = try {{ Read-LaneFileEndLines -Path $f -Cap {cap} }} catch {{ $null }}\n"
        "  if ($null -eq $e) { '-' } else { (& $b $e.first) + '/' + (& $b $e.last) } }\n"
        "ConvertTo-Json -Compress -InputObject @($o)\n")))
    assert len(got) == len(cases)
    enc = lambda s: base64.b64encode(s.encode("utf-8")).decode()
    want = ["-" if o is None else enc(o[0]) + "/" + enc(o[1]) for o in (_r9_end_lines_oracle(c, cap) for c in cases)]
    bad = [(c, g, w) for c, g, w in zip(cases, got, want) if g != w]
    assert not bad, (len(bad), bad[:4])
    by = dict(zip(named, want))
    assert [by[k] == "-" for k in named] == [True, False, False, True, False], by
    assert sum(w == "-" for w in want) >= 100 and sum(w != "-" for w in want) >= 100


_R9_KILL_CUTOFF_PS = r"""
. 'HELPER'
# Fake clocks: a stopped Stopwatch whose elapsed ticks are set, so the worker threads read the same frozen instant. A Process
# that was never started stands in for the child: Kill raises on it, so a faulted worker is a worker that acted.
$fld = [Diagnostics.Stopwatch].GetField('_elapsed', [Reflection.BindingFlags]'NonPublic,Instance')
if ($null -eq $fld) { throw 'Stopwatch._elapsed is gone: the frozen clock needs another route' }
function Set-Frozen($Sw, [double]$Ms) { $Sw.Stop(); $fld.SetValue($Sw, [long]($Ms * [Diagnostics.Stopwatch]::Frequency / 1000)) }
$real = ${function:Start-LaneBoundedChildKill}
function Start-LaneBoundedChildKill {
    param([Parameter(Mandatory)]$Process, [Parameter(Mandatory)][bool]$Tree, [Diagnostics.Stopwatch]$Stopwatch = $null,
        [double]$UntilMs = [double]::PositiveInfinity, [Diagnostics.Stopwatch]$Clock = $null, [double]$BoundMs = [double]::NaN)
    if ($Tree) { return (& $real @PSBoundParameters) }
    # the fallback kill was queued at $queueAt; its worker is scheduled at $workerAt
    Set-Frozen $script:clk $script:workerAt; Set-Frozen $Stopwatch ($script:workerAt - $script:resumeAt)
    $script:single = & $real @PSBoundParameters
    return $script:single
}
$script:LANE_BOUNDED_CHILD_AFTER_ENTRY_HOOK = { Set-Frozen $script:clk $script:resumeAt }
$script:LANE_BOUNDED_CHILD_GRACE_CLOCK_HOOK = { param($realMs, $point)
    $now = if ($point -ceq 'tree' -or $point -ceq 'tree-reap') { $script:resumeAt } elseif ($point -ceq 'single') { $script:queueAt } else { $script:workerAt }
    Set-Frozen $script:clk $now
    return ($now - $script:resumeAt) }
$out = foreach ($r in @(Get-Content -Raw 'ROWS' | ConvertFrom-Json)) {
    $script:resumeAt = [double]$r.resume; $script:queueAt = [double]$r.queue; $script:workerAt = [double]$r.worker
    $script:clk = [Diagnostics.Stopwatch]::new(); Set-Frozen $script:clk 3000
    $script:single = $null
    [AppDomain]::CurrentDomain.SetData('r9-single', $null)
    $script:LANE_BOUNDED_CHILD_KILL_HOOK = if ($r.seam) { { param($p, $tree) if (-not $tree) { [AppDomain]::CurrentDomain.SetData('r9-single', 1) }; throw 'Access is denied' } } else { $null }
    $null = Stop-LaneBoundedChild -Process ([Diagnostics.Process]::new()) -Context 'r9-a2' -GraceMs $r.grace -Clock $script:clk -BoundMs $r.bound 3>$null
    $k = $script:single
    if ($null -eq $k) { 'not-queued'; continue }
    $w = [Diagnostics.Stopwatch]::StartNew()
    $h = if ($r.seam) { $k.Async } else { $k.Task }
    while (-not $h.IsCompleted) { if ($w.ElapsedMilliseconds -gt 20000) { throw 'the kill worker never ran' }; $null = [Threading.Thread]::Yield() }
    $acted = if ($r.seam) { $null -ne [AppDomain]::CurrentDomain.GetData('r9-single') } else { $k.Task.IsFaulted }
    if ($acted) { 'kill' } else { 'nothing' }
}
$out -join ','
"""


def test_nr1_r9_a2_the_fallback_kill_worker_checks_the_same_cutoff_as_the_queueing_side(tmp_path):
    # A2 + TIMING_SWEEP: cleanup is entered at 3000 ms on the caller's clock; the caller resumes at `resume`, where the grace
    # clock starts; the fallback is queued at `queue` and its worker runs at `worker`. The worker acts iff it runs before the
    # EARLIER of the caller's bound and the end of the local grace. Swept over both orders of the two cutoffs, on both sides of
    # each, for the compiled worker and the test-seam worker. Fake clocks, no sleep.
    rows = [dict(resume=3400, grace=2000, bound=5000, queue=4400, worker=5100, seam=s) for s in (False, True)]   # the literal input
    for seam in (False, True):
        for pause in (0, 1, 400, 1999):
            for grace in (500, 2000):
                for bound in (4000, 5000):
                    resume = 3000 + pause
                    local = resume + min(grace, bound - 3000)
                    cutoff = min(bound, local)
                    if resume >= cutoff:
                        continue
                    queue = max(resume, cutoff - 300)
                    for at in sorted({x + d for x in (cutoff, bound, local) for d in (-250, -1, -0.25, 0, 0.25, 1, 100, 1000)}):
                        if at >= queue:
                            rows.append(dict(resume=resume, grace=grace, bound=bound, queue=queue, worker=at, seam=seam))
    f = tmp_path / "r9-a2-rows.json"
    f.write_text(json.dumps(rows), encoding="utf-8")
    got = _nr1_pwsh(tmp_path, "r9-a2.ps1", _R9_KILL_CUTOFF_PS.replace("HELPER", str(REFUSAL_HELPER)).replace("ROWS", str(f))).split(",")
    assert len(got) == len(rows) > 200, (len(got), len(rows))
    want = ["kill" if r["worker"] < min(r["bound"], r["resume"] + min(r["grace"], r["bound"] - 3000)) else "nothing" for r in rows]
    bad = [(r, g, w) for r, g, w in zip(rows, got, want) if g != w]
    assert not bad, (len(bad), bad[:4])
    assert want[:2] == ["nothing", "nothing"] and want.count("kill") >= 50 and want.count("nothing") >= 50


# A stand-in for Task.WaitAll on a fake clock. One pipe (Src) reaches EOF at Eof; the first wait returns to a caller that is
# suspended until ResumeAt. As in the runtime, the result is false when the EOF came after the wait's own end, and the task
# reads completed as soon as the clock has passed the EOF. A task other than Src is the real pipe copy of an exited child.
_R9_FAKE_WAIT_PS = r"""
Add-Type -TypeDefinition @'
using System; using System.Threading.Tasks;
public static class R9FakeWait {
  public static double Now, Eof, ResumeAt; static bool paused; public static TaskCompletionSource<string> Src;
  public static void Arm(double now, double eof, double resumeAt) {
    Now = now; Eof = eof; ResumeAt = resumeAt; paused = false; Src = new TaskCompletionSource<string>(); }
  public static bool WaitAll(Task[] tasks, int ms) {
    foreach (Task t in tasks) if (t != Src.Task && !t.Wait(30000)) throw new TimeoutException("the real pipe copy did not end");
    double end = Now + ms; bool closed = Eof <= end;
    Now = closed ? Math.Max(Now, Eof) : end;
    if (!paused) { paused = true; if (ResumeAt > Now) Now = ResumeAt; }
    if (Eof <= Now) Src.TrySetResult("");
    return closed; }
}
'@
"""

_R9_LOOKUP_OUTPUT_PS = _R9_FAKE_WAIT_PS + r"""
. 'HELPER'
$script:LANE_BOUNDED_CHILD_CLOCK_HOOK = { param($realMs, $point)
    if ($point -cin @('start', 'start-wait', 'started', 'write', 'stdin', 'stdin-done', 'exit')) { return 0.0 }
    if ($point -ceq 'exited') { [R9FakeWait]::Now = $script:exitAt }
    return [R9FakeWait]::Now }
$out = foreach ($r in @(Get-Content -Raw 'ROWS' | ConvertFrom-Json)) {
    $script:exitAt = [double]$r.exit
    [R9FakeWait]::Arm(0, [double]$r.eof, [double]$r.resume)
    $script:LANE_BOUNDED_CHILD_UNCONFIRMED.Clear()
    $v = Invoke-LaneBoundedChild -Exe $env:ComSpec -ArgumentList @('/d', '/c', 'set /p x= & echo ok& exit 0') -StdinText '' -TimeoutMs 15000 3>$null
    '{0}:{1}' -f $(if ($null -eq $v) { 'null' } else { $v.Trim() }), (@($script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray() | ForEach-Object { $_.Reason }) -join '+')
}
$out -join ','
"""


def _r9_patched(text, swaps):
    for old, new in swaps:
        assert text.count(old) == 1, (old, text.count(old))
        text = text.replace(old, new)
    return text


def test_nr1_r9_a3_an_eof_after_the_fixed_end_of_the_output_grace_never_counts(tmp_path):
    # A3 + TIMING_SWEEP: the output grace ends 2000 ms after the child's exit was seen, once. The exit, the EOF of stderr and the
    # instant a suspended caller comes back are swept across that end and across the 15000 ms deadline. The output is taken iff
    # the EOF was SEEN by the end of the grace and by the deadline. Fake clock; the child is a real cmd that exits at once.
    helper = tmp_path / "r9-a3-helper.ps1"
    helper.write_text(_r9_patched(REFUSAL_HELPER.read_text(encoding="utf-8"), (
        ("$p.StandardError.ReadToEndAsync()", "[R9FakeWait]::Src.Task"),
        ("[System.Threading.Tasks.Task]::WaitAll(", "[R9FakeWait]::WaitAll("))), encoding="utf-8")
    rows = [dict(exit=500, eof=5200, resume=5000)]   # the literal input
    rows += [dict(exit=x, eof=x + e, resume=(x + s if s else 0)) for x in (500, 12999, 13001, 15000)
             for e in (0, 1, 249, 250, 1999, 2000, 2001, 2250, 4700) for s in (0, 1000, 2000, 2001, 4500)]
    f = tmp_path / "r9-a3-rows.json"
    f.write_text(json.dumps(rows), encoding="utf-8")
    got = _nr1_pwsh(tmp_path, "r9-a3.ps1", _R9_LOOKUP_OUTPUT_PS.replace("HELPER", str(helper)).replace("ROWS", str(f))).split(",")
    assert len(got) == len(rows), (len(got), len(rows))
    seen = [max(r["eof"], r["resume"]) for r in rows]
    want = ["ok" if s <= r["exit"] + 2000 and s <= 15000 else "null" for r, s in zip(rows, seen)]
    bad = [(r, g, w) for r, g, w in zip(rows, got, want) if g.split(":")[0] != w]
    assert not bad, (len(bad), bad[:4])
    assert want.count("ok") >= 20 and want.count("null") >= 100
    # an output that is refused for its lateness is named for the receipt; one that is taken names nothing
    late = [(r, g) for r, g, s in zip(rows, got, seen) if (s > r["exit"] + 2000) != ("output-" in g)]
    assert not late, late[:4]


_R9_DRAIN_ROWS = [(eof, resume) for eof in (0, 1, 5000, 9999, 10000, 10001, 10010, 11999, 12000, 15000, 10 ** 9)
                  for resume in (0, 10000, 10001, 10020, 20000)]


def test_nr1_r9_a4_a_drain_wait_that_expired_is_incomplete_whatever_the_tasks_say_later(tmp_path):
    # A4 + TIMING_SWEEP: WaitAll returned false at the 10000 ms grace, the pipe closed at 10010 ms, and the runner looked at
    # IsCompleted at 10020 ms: a clean drain. The result of the wait decides now. The EOF and the instant the runner comes back
    # are swept across the grace, for each pipe, in the runner's drain and in the contained Claude host's.
    src = (COORD / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    m = re.search(r"(?ms)^function Complete-BoundedOutputDrain \{.*?^\}\r?\n", src)
    gate = [l for l in src.splitlines() if l.startswith(("$outputDrainTimedOut = [bool]", "$outputEvidenceIncomplete = [bool]"))]
    assert m and len(gate) == 2, gate
    host = src.split("$hostSource = @'", 1)[1].split("\n'@", 1)[0]
    host = host[host.index("$both="):host.index("$enc=")]
    assert host.count("::WaitAll(") == 2 and m.group(0).count("::WaitAll(") == 2
    want = [[int(eof > 10000)] * 2 for eof, _ in _R9_DRAIN_ROWS for _pipe in (0, 1)]
    runner = m.group(0).replace("[System.Threading.Tasks.Task]::WaitAll(", "[R9FakeWait]::WaitAll(")
    got = json.loads(_nr1_pwsh(tmp_path, "r9-a4-runner.ps1", _R9_FAKE_WAIT_PS + runner + (
        "\nSet-StrictMode -Version Latest\n$o = foreach ($r in @(" + ", ".join(f"@({e}, {r})" for e, r in _R9_DRAIN_ROWS) + ")) { foreach ($pipe in 0, 1) {\n"
        "  [R9FakeWait]::Arm(0, $r[0], $r[1]); $t = @([R9FakeWait]::Src.Task, [Threading.Tasks.Task]::CompletedTask)\n"
        "  $a = [IO.MemoryStream]::new(); $b = [IO.MemoryStream]::new(); $hostDrain = $null\n"
        "  $drain = Complete-BoundedOutputDrain -OutTask $t[$pipe] -ErrTask $t[1 - $pipe] -OutBuf $a -ErrBuf $b -OutStream $a -ErrStream $b -GraceMs 10000\n"
        "  " + "\n  ".join(gate) + "\n"
        "  , @([int]$outputDrainTimedOut, [int]$outputEvidenceIncomplete) } }\n"
        "ConvertTo-Json -Compress -InputObject @($o)\n")))
    pairs = [(e, r, p) for e, r in _R9_DRAIN_ROWS for p in (0, 1)]
    bad = [(k, g, w) for k, g, w in zip(pairs, got, want) if g != w]
    assert len(got) == len(want) and not bad, (len(bad), bad[:4])
    marker = tmp_path / "r9-a4-host-drain.json"
    got = json.loads(_nr1_pwsh(tmp_path, "r9-a4-host.ps1", _R9_FAKE_WAIT_PS + (
        "Set-StrictMode -Version Latest\n$ErrorActionPreference = 'Stop'\n"
        f"$launch = [pscustomobject]@{{ drainGraceMs = 10000; drainPath = '{marker}' }}\n"
        "$o = foreach ($r in @(" + ", ".join(f"@({e}, {r})" for e, r in _R9_DRAIN_ROWS) + ")) { foreach ($pipe in 0, 1) {\n"
        "  if (Test-Path -LiteralPath $launch.drainPath) { Remove-Item -LiteralPath $launch.drainPath }\n"
        "  [R9FakeWait]::Arm(0, $r[0], $r[1]); $t = @([R9FakeWait]::Src.Task, [Threading.Tasks.Task]::CompletedTask)\n"
        "  $ot = $t[$pipe]; $et = $t[1 - $pipe]; $os = [IO.MemoryStream]::new(); $es = [IO.MemoryStream]::new()\n"
        + host.replace("[Threading.Tasks.Task]::WaitAll(", "[R9FakeWait]::WaitAll(") + "\n"
        "  [int](Test-Path -LiteralPath $launch.drainPath) } }\n"
        "ConvertTo-Json -Compress -InputObject @($o)\n")))
    bad = [(k, g, w[0]) for k, g, w in zip(pairs, got, want) if g != w[0]]
    assert len(got) == len(want) and not bad, (len(bad), bad[:4])


def test_nr1_r9_a5_a_parked_refusal_carries_no_retry_interval(tmp_path):
    # A5: the first terminal line ended with " Try again in 60 seconds.", and the receipt that parks the card also said
    # retryAfter "60 seconds". The other kinds keep the interval the provider names.
    line = REAL_CODEX_CONTENT_FILTER_LINE
    for suffix in (" Try again in 60 seconds.", " try again at 5 PM.", " Please try again after 3 hours"):
        stderr = REAL_CODEX_CONTENT_FILTER_STDERR.replace(line, line + suffix, 1)
        r = _classify(tmp_path, stderr, "codex", prompt="Review PR #880", answer="", provider_event="provider-content-filter")
        assert r["kind"] == "provider-content-filter" and suffix.strip() in r["match"], r
        assert r["retryAfter"] is None and r["remedy"] == CONTENT_FILTER_REMEDY, (suffix, r)
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", REAL_CODEX_CONTENT_FILTER_STDERR.replace(line, line + " Try again in 60 seconds.", 1),
                                      "Review PR #880", exit_code=1, receipt=True, rollout=_content_filter_rollout())
    assert w["state"] == "refused" and w["exit"] == 125 and w["refusal"]["retryAfter"] is None, w
    for text, kind in (("ERROR: rate limited. Try again in 60 seconds.\n", None),
                       ("ERROR: HTTP 429. Try again in 60 seconds.\n", "provider-rate-limit"),
                       ("ERROR: You've hit your usage limit. Try again in 60 seconds.\n", "provider-usage-limit"),
                       ("ERROR: not logged in. Try again in 60 seconds.\n", "provider-auth")):
        r = _classify(tmp_path, text, "codex", prompt="Review", answer="")
        assert r["retryAfter"] == "60 seconds" and (kind is None or r["kind"] == kind), (text, r)


def test_nr1_r9_a7_the_content_filter_kind_is_read_for_the_codex_engine_only(tmp_path):
    # A7: the proof is a codex session event; a direct caller with another engine got the kind with engine=gemini
    for engine, want in (("codex", "provider-content-filter"), ("gemini", None), ("unknown", None), ("claude", None)):
        r = _classify(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR, engine, prompt="Review PR #880", answer="",
                      provider_event="provider-content-filter")
        assert (r["kind"] if r else None) == want, (engine, r)
    # another engine keeps the legacy kinds it always had
    assert _classify(tmp_path, "ERROR: HTTP 429\n", "gemini", answer="")["kind"] == "provider-rate-limit"


def test_nr1_r9_a8_the_remedy_check_refuses_a_text_that_allows_a_retry(tmp_path, monkeypatch):
    # A8: "Retry immediately. Notify the hub ruling owner." passed every word check. The remedy is compared as a whole text;
    # this row runs the remedy test itself against a helper that carries that mutation, and it must fail.
    text = REFUSAL_HELPER.read_text(encoding="utf-8")
    assert text.count("'" + CONTENT_FILTER_REMEDY + "'") == 1
    mutant = tmp_path / "r9-a8-helper.ps1"
    mutant.write_text(text.replace(CONTENT_FILTER_REMEDY, "Retry immediately. Notify the hub ruling owner."), encoding="utf-8")
    monkeypatch.setitem(globals(), "REFUSAL_HELPER", mutant)
    with pytest.raises(AssertionError, match="Retry immediately"):
        test_content_filter_the_real_pr880_codex_stderr_is_a_provider_content_filter_refusal(tmp_path)


_BOUNDED_CHILD_LATE_RESULT_PS = r"""
$ErrorActionPreference = 'Stop'
. 'HELPER'
$exe = (Get-Process -Id $PID).Path
$say = "[Console]::Out.Write('provider-content-filter'); exit 0"
function Invoke-Late([string]$Label, $Hook) {
    $script:LANE_BOUNDED_CHILD_AFTER_WRITE_HOOK = $Hook
    $script:LANE_BOUNDED_CHILD_UNCONFIRMED = [System.Collections.Generic.List[object]]::new()
    $w = @()
    $r = Invoke-LaneBoundedChild -Exe $exe -TimeoutMs 3000 -StdinText '' -WarningVariable w -WarningAction SilentlyContinue -ArgumentList @(
        '-NoLogo', '-NoProfile', '-NonInteractive', '-Command', $say)
    $script:LANE_BOUNDED_CHILD_AFTER_WRITE_HOOK = $null
    ('CASE|{0}|null={1}|out={2}|count={3}|warn={4}' -f $Label, ($null -eq $r), [string]$r, @($script:LANE_BOUNDED_CHILD_UNCONFIRMED).Count, @($w).Count)
}
# the parent is descheduled between the stdin write and the deadline measurement, past the deadline; the child has exited 0
Invoke-Late 'late' { Start-Sleep -Milliseconds 3600 }
Invoke-Late 'control' $null
"""


def test_content_filter_r5b_a1_a_result_arriving_after_the_deadline_reads_null(tmp_path):
    # adversary r5 pass 12 A1 (major, introduced): the deadline bounded the WAIT only. A parent descheduled past it finds the
    # child already exited (WaitForExit(0) is true), so its output was returned late and accepted as a refusal. The deadline
    # is a deadline on the RESULT: a late result reads null, and the exited child is reaped without an unconfirmed entry.
    script = tmp_path / "bounded-child-late.ps1"
    script.write_text(_BOUNDED_CHILD_LATE_RESULT_PS.replace("HELPER", str(REFUSAL_HELPER)), encoding="utf-8", newline="")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script)], text=True,
                         capture_output=True, timeout=120)
    assert out.returncode == 0, out.stderr + out.stdout
    cases = {}
    for line in out.stdout.splitlines():
        if line.startswith("CASE|"):
            parts = line.split("|")
            cases[parts[1]] = dict(p.split("=", 1) for p in parts[2:])
    assert set(cases) == {"late", "control"}, out.stdout
    assert cases["late"]["null"] == "True" and cases["late"]["out"] == "" and cases["late"]["count"] == "0", cases["late"]
    # control: the same child inside the deadline returns its output
    assert cases["control"]["null"] == "False" and cases["control"]["out"] == "provider-content-filter", cases["control"]
    assert cases["control"]["count"] == "0" and cases["control"]["warn"] == "0", cases["control"]


_BOUNDED_CHILD_OVERRUN_AFTER_ACCEPT_PS = r"""
$ErrorActionPreference = 'Stop'
. 'HELPER'
$exe = (Get-Process -Id $PID).Path
$say = "[Console]::Out.Write('provider-content-filter'); exit 0"
$script:LANE_ROLLOUT_LOOKUP_OUTPUT_GRACE_MS = 200
function Invoke-Paused([string]$Label, $Hook) {
    $script:LANE_BOUNDED_CHILD_CLOCK_HOOK = $Hook
    $script:LANE_BOUNDED_CHILD_UNCONFIRMED = [System.Collections.Generic.List[object]]::new()
    $r = Invoke-LaneBoundedChild -Exe $exe -TimeoutMs 3000 -StdinText '' -WarningAction SilentlyContinue -ArgumentList @(
        '-NoLogo', '-NoProfile', '-NonInteractive', '-Command', $say)
    $script:LANE_BOUNDED_CHILD_CLOCK_HOOK = $null
    $reasons = @(foreach ($u in $script:LANE_BOUNDED_CHILD_UNCONFIRMED.ToArray()) { [string]$u.Reason }) -join ','
    ('CASE|{0}|null={1}|reasons={2}' -f $Label, ($null -eq $r), $reasons)
}
# real: the accept check passes, then the caller is descheduled until past TimeoutMs + grace + slack (3450 ms)
Invoke-Paused 'paused' { param($ms, $pt) if ($pt -ceq 'accept') { Start-Sleep -Milliseconds ([Math]::Max(0, [int](3700 - $ms))) }; $ms }
# fake clock: the finally's read swept across the overrun bound
foreach ($f in 0, 1000, 3000, 3200, 3449, 3450, 3451, 3500, 4000, 6000, 9000) {
    $script:F = [double]$f
    Invoke-Paused "sweep-$f" { param($ms, $pt) if ($pt -ceq 'finally') { $script:F } else { $ms } }
}
Invoke-Paused 'control' $null
"""


def test_nr1_r3_p4a3_a_result_accepted_before_a_diagnosed_overrun_reads_null(tmp_path):
    # pass on e1ec1c42 A3 (major, introduced): the accept check passed at <= TimeoutMs, then the caller was descheduled past
    # TimeoutMs + grace + slack before the finally. The finally recorded deadline-overrun, but `return $res` had already
    # handed the kind out, so one receipt carried a diagnosed overrun AND refused/125. A recorded overrun now voids the
    # result. Sweep (TIMING_SWEEP): the finally's clock read from 0 to 9000 ms across the 3450 ms bound, plus one real pause.
    script = tmp_path / "bounded-child-overrun.ps1"
    script.write_text(_BOUNDED_CHILD_OVERRUN_AFTER_ACCEPT_PS.replace("HELPER", str(REFUSAL_HELPER)), encoding="utf-8",
                      newline="")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script)], text=True,
                         capture_output=True, timeout=300)
    assert out.returncode == 0, out.stderr + out.stdout
    cases = {}
    for line in out.stdout.splitlines():
        if line.startswith("CASE|"):
            parts = line.split("|")
            cases[parts[1]] = dict(p.split("=", 1) for p in parts[2:])
    assert cases["paused"] == {"null": "True", "reasons": "deadline-overrun"}, cases["paused"]
    bad = []
    for f in (0, 1000, 3000, 3200, 3449, 3450, 3451, 3500, 4000, 6000, 9000):
        over = f > 3000 + 200 + 250
        want = {"null": str(over), "reasons": "deadline-overrun" if over else ""}
        if cases[f"sweep-{f}"] != want:
            bad.append((f, cases[f"sweep-{f}"], want))
    assert not bad, bad
    assert cases["control"] == {"null": "False", "reasons": ""}, cases["control"]


_BOUNDED_CHILD_TERMINATION_PS = r"""
$ErrorActionPreference = 'Stop'
. 'HELPER'
$exe = (Get-Process -Id $PID).Path
function Invoke-Case([string]$Label, [int]$TimeoutMs, $Hook, [string]$Body, [string]$StdinText = '') {
    $pidFile = 'TMP\' + $Label + '.pid'
    $cmd = $Body.Replace('PIDFILE', $pidFile)
    $script:LANE_BOUNDED_CHILD_KILL_HOOK = $Hook
    $script:LANE_BOUNDED_CHILD_UNCONFIRMED = [System.Collections.Generic.List[object]]::new()
    $w = @()
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $r = Invoke-LaneBoundedChild -Exe $exe -TimeoutMs $TimeoutMs -StdinText $StdinText -WarningVariable w -WarningAction SilentlyContinue -ArgumentList @(
        '-NoLogo', '-NoProfile', '-NonInteractive', '-Command', $cmd)
    $ms = $sw.ElapsedMilliseconds
    $script:LANE_BOUNDED_CHILD_KILL_HOOK = $null
    $target = 0
    $alive = $false
    if (Test-Path $pidFile) {
        # adversary r4 pass 2 A2: the file carries "pid,start-ticks", so a reused PID is never taken for the owned child
        $parts = ([string](Get-Content $pidFile)).Trim().Split(',')
        $target = [int]$parts[0]
        $proc = Get-Process -Id $target -ErrorAction SilentlyContinue
        $alive = ($null -ne $proc) -and ($proc.StartTime.Ticks -eq [long]$parts[1])
    }
    $u = @($script:LANE_BOUNDED_CHILD_UNCONFIRMED)
    $reason = ''
    $owned = $false
    if ($u.Count -ge 1) {
        $reason = [string]$u[0].Reason
        try { $owned = ($null -ne $u[0].Process) -and (-not $u[0].Process.HasExited) } catch { $owned = $false }
    }
    ('CASE|{0}|null={1}|alive={2}|count={3}|reason={4}|owned={5}|warn={6}|ms={7}' -f $Label, ($null -eq $r), $alive, $u.Count, $reason, $owned, @($w).Count, $ms)
    if ($alive) { Stop-Process -Id $target -Force -ErrorAction SilentlyContinue }
}
$sleep = "[IO.File]::WriteAllText('PIDFILE', [string]`$PID + ',' + (Get-Process -Id `$PID).StartTime.Ticks); Start-Sleep -Seconds 120"
$deny = { param($p, $tree) throw [System.ComponentModel.Win32Exception]::new('Access is denied') }
$noop = { param($p, $tree) }
$killThenThrow = { param($p, $tree) $p.Kill($true); throw [System.ComponentModel.Win32Exception]::new('Access is denied') }
Invoke-Case 'deny' 3000 $deny $sleep
Invoke-Case 'noop' 3000 $noop $sleep
# a lone surrogate cannot be encoded strictly: the exception fires AFTER the child started, in the cleanup branch
Invoke-Case 'cleanup' 3000 $deny $sleep ([string][char]0xD800)
Invoke-Case 'tree' 3000 $killThenThrow $sleep
foreach ($bad in -1, 0, 600001) {
    $rejected = $false
    try { $null = Invoke-LaneBoundedChild -Exe $exe -TimeoutMs $bad -ArgumentList @('-NoLogo', '-NoProfile', '-Command', 'exit 0') } catch { $rejected = $true }
    ('RANGE|{0}|rejected={1}' -f $bad, $rejected)
}
Invoke-Case 'control' 3000 $null $sleep
$held = "`$g = Start-Process -FilePath '$exe' -ArgumentList '-NoLogo','-NoProfile','-Command','Start-Sleep -Seconds 60' -NoNewWindow -PassThru; [IO.File]::WriteAllText('PIDFILE', [string]`$g.Id + ',' + `$g.StartTime.Ticks); exit 0"
Invoke-Case 'held' 10000 $null $held
"""


def test_content_filter_r4_a1_an_unconfirmed_child_termination_is_explicit_and_keeps_ownership(tmp_path):
    # sol r3b (blocker): Invoke-LaneBoundedChild killed on overrun with `try { Kill($true) } catch { }`, ignored the reap
    # result, returned ordinary null, and Dispose()d the handle -- so a kill that FAILED (Access is denied) left a live
    # child that nothing owned or reported. The termination must be CONFIRMED (killed and reaped); when it is not, the
    # failure is explicit (a registry entry, a warning) and the handle is kept. The timeout branch, the exception-cleanup
    # branch and a child that exited while a descendant still held stdout open are the same class.
    script = tmp_path / "bounded-child-termination.ps1"
    script.write_text(_BOUNDED_CHILD_TERMINATION_PS.replace("HELPER", str(REFUSAL_HELPER)).replace("TMP", str(tmp_path)),
                      encoding="utf-8", newline="")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script)], text=True,
                         capture_output=True, timeout=240)
    assert out.returncode == 0, out.stderr + out.stdout
    cases = {}
    for line in out.stdout.splitlines():
        if line.startswith("CASE|"):
            parts = line.split("|")
            cases[parts[1]] = dict(p.split("=", 1) for p in parts[2:])
    assert set(cases) == {"deny", "noop", "cleanup", "tree", "control", "held"}, out.stdout
    ranges = {}
    for line in out.stdout.splitlines():
        if line.startswith("RANGE|"):
            _, bad, flag = line.split("|")
            ranges[bad] = flag.split("=", 1)[1]
    # a kill that throws, and a kill that silently does nothing: the child survives, the failure is explicit, the handle kept
    for label in ("deny", "noop", "cleanup"):
        c = cases[label]
        assert c["null"] == "True" and c["alive"] == "True", (label, c)
        assert c["count"] == "1" and c["reason"] == "process-survived-kill" and c["owned"] == "True", (label, c)
        assert int(c["warn"]) >= 1, (label, c)
    # adversary r4 A1: the whole termination (tree kill, reap, single kill, reap) shares ONE 2000 ms grace, so the caller's
    # wall clock stays within TimeoutMs + the grace (+ margin) even when both kills fail. Two full reaps took ~7000 ms.
    for label in ("deny", "noop"):
        assert int(cases[label]["ms"]) < 3000 + 2000 + 1000, (label, cases[label])
    assert int(cases["cleanup"]["ms"]) < 2000 + 1500, cases["cleanup"]
    # adversary r4 A2: TimeoutMs is a finite positive deadline; -1 (infinite Task.Wait), 0 and an absurd value are refused
    assert ranges == {"-1": "True", "0": "True", "600001": "True"}, ranges
    # a tree kill that threw although the parent died: descendant containment is unconfirmed, so it is reported too
    c = cases["tree"]
    assert c["null"] == "True" and c["alive"] == "False" and c["count"] == "1" and c["reason"] == "tree-kill-failed", c
    assert int(c["warn"]) >= 1, c
    # control: a confirmed kill and reap is silent
    c = cases["control"]
    assert c["null"] == "True" and c["alive"] == "False" and c["count"] == "0" and c["warn"] == "0", c
    # the child exited but a grandchild holds stdout open: nothing can prove the tree is gone, and that is reported
    c = cases["held"]
    assert c["null"] == "True" and c["count"] == "1" and c["reason"] == "output-held-open" and int(c["warn"]) >= 1, c
    assert int(c["ms"]) < 10000, c


def test_content_filter_r4_a2_a_sessions_root_on_a_vanished_drive_reads_null_and_never_throws(tmp_path):
    # adversary r4 pass 2 A1 (major, introduced): Join-Path on a root whose DRIVE no longer exists is a terminating error,
    # and it ran OUTSIDE the lookup's try, so it escaped to Invoke-Lane's outer handler (state=failed) instead of
    # ended-incomplete. The root is now built by Path.Combine inside the try; any failure reads null.
    gone = next((c for c in "QPONMLKJIHGFEDCBA" if not os.path.exists(f"{c}:\\")), None)
    assert gone, "no unused drive letter"
    (tmp_path / "ev-stderr.txt").write_text(REAL_CODEX_CONTENT_FILTER_STDERR, encoding="utf-8", newline="")
    cmd = ("Remove-Item Env:MLV_CODEX_SESSIONS_DIR -ErrorAction SilentlyContinue; "
           f"$env:CODEX_HOME = '{gone}:\\codex'; . '{REFUSAL_HELPER}'; "
           f"$t = [IO.File]::ReadAllText('{tmp_path / 'ev-stderr.txt'}'); "
           "$k = Get-CodexRolloutProviderEventKind -Text $t -NotBefore ((Get-Date).ToUniversalTime().AddMinutes(-1)) -ErrorAction Stop; "
           "'KIND=' + [string]$k")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], text=True, capture_output=True)
    assert out.returncode == 0 and out.stdout.strip().splitlines()[-1] == "KIND=", out.stderr + out.stdout


def test_content_filter_r3_a1_an_overrunning_lookup_books_ended_incomplete_exit_1(tmp_path, monkeypatch):
    # (a) end to end: this run's genuine terminal cyber_policy event, but the child lookup overruns its deadline (the
    # in-process prelude seam, which can only make the lookup slower; NARROWED-1 r3 pass on e1ec1c42 A5 retired the
    # environment delay variable). Ended-incomplete / 1, never refused, within budget.
    monkeypatch.setenv("MLV_ROLLOUT_LOOKUP_TIMEOUT_MS", "3000")
    t0 = time.monotonic()
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880",
                                      exit_code=1, receipt=True, rollout=_content_filter_rollout(),
                                      pre_lookup="$script:LANE_ROLLOUT_LOOKUP_TEST_PRELUDE = 'Start-Sleep -Milliseconds 120000'\n")
    assert time.monotonic() - t0 < 60
    assert w["refusal"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, w
    # the environment can lower the deadline but never raise it above the 15 s default
    for value, want in (("3000", 3000), ("999999", 15000), ("0", 15000), ("-5", 15000), ("abc", 15000), ("", 15000)):
        monkeypatch.setenv("MLV_ROLLOUT_LOOKUP_TIMEOUT_MS", value)
        out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                              f". '{REFUSAL_HELPER}'; 'MS=' + (Get-LaneRolloutLookupTimeoutMs)"], text=True, capture_output=True)
        assert out.returncode == 0, out.stderr
        assert out.stdout.strip().splitlines()[-1] == f"MS={want}", (value, out.stdout)
    # control: without the delay the same run is refused / 125 through the child
    monkeypatch.delenv("MLV_ROLLOUT_LOOKUP_TIMEOUT_MS")
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880",
                                      exit_code=1, receipt=True, rollout=_content_filter_rollout())
    assert w["state"] == "refused" and w["exit"] == 125, w


def test_nr1_r3_p4a5_an_inherited_test_delay_variable_never_slows_the_production_lookup(tmp_path, monkeypatch):
    # pass on e1ec1c42 A5 (major, introduced): the lookup child slept for MLV_ROLLOUT_LOOKUP_TEST_DELAY_MS whenever the lane
    # inherited it, so an ordinary codex lane with the genuine PR880 event booked ended-incomplete / 1. Test behaviour is
    # in-process only now: the inherited variable is ignored and the run is refused / 125.
    monkeypatch.setenv("MLV_ROLLOUT_LOOKUP_TEST_DELAY_MS", "120000")
    monkeypatch.setenv("MLV_ROLLOUT_LOOKUP_TIMEOUT_MS", "3000")
    w = _run_invoke_lane_codex_wiring(tmp_path, None, "", REAL_CODEX_CONTENT_FILTER_STDERR, "Review PR #880",
                                      exit_code=1, receipt=True, rollout=_content_filter_rollout())
    assert w["eventKind"] == "provider-content-filter" and w["state"] == "refused" and w["exit"] == 125, w
    assert "MLV_ROLLOUT_LOOKUP_TEST_DELAY_MS" not in REFUSAL_HELPER.read_text(encoding="utf-8")


def test_content_filter_r3_a2_a_one_element_json_array_line_is_not_an_object(tmp_path):
    # adversary r2 pass 3 A2: ConvertFrom-Json unwraps a one-element array, so `[{"type":"session_meta",...}]` passed.
    stderr = REAL_CODEX_CONTENT_FILTER_STDERR
    _, text = _content_filter_rollout()
    rows = [json.loads(r) for r in text.splitlines()]
    for label, first, last in (("meta as array", [rows[0]], rows[2]), ("event as array", rows[0], [rows[2]]),
                               ("both as arrays", [rows[0]], [rows[2]])):
        root = tmp_path / ("arr-" + label.replace(" ", "-"))
        _write_rollout(root, json.dumps(first) + "\n" + json.dumps(rows[1]) + "\n" + json.dumps(last) + "\n")
        assert _rollout_event_kind(tmp_path, stderr, root) is None, label
    # adversary r3b A2 (and siblings): a NESTED one-element array -- payload or error -- enumerates through member access
    meta_payload_arr = dict(rows[0], payload=[rows[0]["payload"]])
    last_payload_arr = dict(rows[2], payload=[rows[2]["payload"]])
    error_arr = dict(rows[2], payload=dict(rows[2]["payload"], error=[rows[2]["payload"]["error"]]))
    for label, first, last in (("meta payload as array", meta_payload_arr, rows[2]),
                               ("event payload as array", rows[0], last_payload_arr),
                               ("event error as array", rows[0], error_arr)):
        root = tmp_path / ("arr-" + label.replace(" ", "-"))
        _write_rollout(root, json.dumps(first) + "\n" + json.dumps(rows[1]) + "\n" + json.dumps(last) + "\n")
        assert _rollout_event_kind(tmp_path, stderr, root) is None, label
    control = tmp_path / "arr-control"
    _write_rollout(control, json.dumps(rows[0]) + "\n" + json.dumps(rows[1]) + "\n" + json.dumps(rows[2]) + "\n")
    assert _rollout_event_kind(tmp_path, stderr, control) == "provider-content-filter"


def test_content_filter_negative_rows_prose_and_bare_words_are_not_a_refusal(tmp_path):
    # r2: rows 6 and 7 pass the provider event too, so each still proves its own rule with the signal present.
    CF = "provider-content-filter"
    # 1. a lane that ANSWERED, whose stderr carries the line as tool output (the luna r2d shape): not refused.
    stderr_quoting = "exec\npwsh -Command Get-Content sol-001.err.txt\n" + REAL_CODEX_CONTENT_FILTER_LINE_ASCII + "\ntokens used\n"
    assert _classify(tmp_path, stderr_quoting, "codex", prompt="Review", answer=REAL_SIZED_CODEX_ANSWER) is None
    # 2. a normal answer whose prose mentions cybersecurity, a content filter, even the provider sentence: not refused.
    prose = ("The patch hardens the decoder; I see no cybersecurity risk here and the content filter played no part. "
             "An earlier key said: This content was flagged for possible cybersecurity risk. If this seems wrong, try "
             "rephrasing your request.")
    assert _classify(tmp_path, REAL_CODEX_CONTENT_FILTER_STDERR, "codex", prompt="Review", answer=prose) is None
    # 3. ERROR-framed narration that only names the words, never the provider's sentence: no kind, not refused.
    for bare in ("ERROR: cybersecurity scan of the content filter config failed",
                 "ERROR: content filter tripped on fixture 3",
                 "ERROR: This content was flagged for review by the linter",
                 "ERROR: flagged for possible cybersecurity risk in tests/fuzz (see SECURITY.md)"):
        assert _refusal_kinds(tmp_path, bare) == [], bare
        assert _classify(tmp_path, bare + "\n", "codex", prompt="Review", answer="") is None, bare
    # 4. the line quoted in a PROMPT is echoed by codex as one block and removed: not refused.
    prompt = "Classify this stderr line:\n" + REAL_CODEX_CONTENT_FILTER_LINE
    echoed = "OpenAI Codex v0.168.0\n--------\nuser\n" + prompt + "\ncodex\ntokens used\n12\n"
    assert _classify(tmp_path, echoed, "codex", prompt=prompt, answer="") is None
    # 6. adversary r1 A1 (introduced): an exit-0 lane asked to print a historical stderr line answers with exactly the
    # ERROR-framed sentence, and its own stderr carries the same line as tool output. The prompt does not contain the
    # line, so the requested-output exemption does not apply; the content filter is a NO-ANSWER kind (every measured
    # refusal: empty stdout), so an answer is never content-filter corroboration. Complete, not refused, exit 0.
    a1_line = ("ERROR: This content was flagged for possible cybersecurity risk. If this seems wrong, try rephrasing your "
               "request.")
    a1_prompt = "Print the first line of sol-001.err.txt verbatim."
    a1_stderr = "exec\npwsh -Command Get-Content sol-001.err.txt\n" + a1_line + "\ntokens used\n"
    assert _classify(tmp_path, a1_stderr, "codex", prompt=a1_prompt, answer=a1_line, provider_event=CF) is None
    for answer in (a1_line, REAL_CODEX_CONTENT_FILTER_LINE, a1_line + "\n" + REAL_CODEX_CONTENT_FILTER_LINE_ASCII):
        for last, stdout in _r8_deliveries(answer):
            w = _run_invoke_lane_codex_wiring(tmp_path, last, stdout, a1_stderr + REAL_CODEX_CONTENT_FILTER_LINE + "\n",
                                              a1_prompt, receipt=True)
            assert w["refusal"] is None, (answer, last, stdout, w)
            assert w["state"] == "complete" and w["exit"] == 0, (answer, w)
    # 7. adversary r1 pass 2 A1 (introduced): no answer, and the line is HISTORICAL tool output, not the run's end.
    #    (a) pass 2's exact input: the run printed the line as tool output, then the runner killed it at its timeout.
    read = "exec\npwsh -Command Get-Content sol-001.err.txt\n"
    a2_stderr = read + a1_line + "\n"
    a2_prompt = "Read sol-001.err.txt, then analyze the report."
    assert _classify(tmp_path, a2_stderr, "codex", prompt=a2_prompt, answer="", timed_out=True, provider_event=CF) is None
    #    (b) the same with the whole historical transcript tail read, footer included: a timeout is never this kind.
    full_read = read + REAL_CODEX_CONTENT_FILTER_LINE + "\n" + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n113,715\n"
    assert _classify(tmp_path, full_read, "codex", prompt=a2_prompt, answer="", timed_out=True, provider_event=CF) is None
    for stderr in (a2_stderr, full_read):
        w = _run_invoke_lane_codex_wiring(tmp_path, None, "", stderr, a2_prompt, exit_code=-1, receipt=True, timed_out=True)
        assert w["refusal"] is None and w["exit"] == 124 and w["state"] != "refused", (stderr, w)
    #    (c) not timed out, but the line is not terminal: no footer, or more work after it (the run went on, then died).
    for stderr in (a2_stderr,
                   read + REAL_CODEX_CONTENT_FILTER_LINE + "\ncodex\nThe report shows a content-filter refusal.\n",
                   read + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\n113,715\ncodex\nNow the diff.\n",
                   read + REAL_CODEX_CONTENT_FILTER_LINE + "\ntokens used\nmany\n"):
        assert _classify(tmp_path, stderr, "codex", prompt=a2_prompt, answer="", provider_event=CF) is None, stderr
        w = _run_invoke_lane_codex_wiring(tmp_path, None, "", stderr, a2_prompt, exit_code=1, receipt=True)
        assert w["refusal"] is None and w["state"] == "ended-incomplete" and w["exit"] == 1, (stderr, w)
    # 5. claude: a SUCCESSFUL envelope that quotes the sentence is not a refusal (text never classifies is_error=false).
    env = json.dumps({"type": "result", "subtype": "success", "is_error": False,
                      "result": "codex said: " + REAL_CODEX_CONTENT_FILTER_LINE}) + "\n"
    assert _classify(tmp_path, "", "claude", answer=env) is None


def test_r3_adv_a1_an_unterminated_final_fence_counts_only_as_one_complete_strict_object(tmp_path):
    # adversary r3 A1, narrowed by the real-receipt replay: an open fence at the end of the answer runs to the end,
    # and its body is judged as a whole. Two REAL complete codex receipts (fleet-runs 20260906T160250Z and
    # 20260906T191539Z) end in an unclosed ```json fence around a complete verdict object, so that shape completes.
    prose = "x" * 130 + "\n"
    approve = '{"verdict":"APPROVE"}'
    for tail in ('```json\n' + approve + '\n', '~~~json\n' + approve, '```json\n' + approve):
        r = _work_evidence(tmp_path, "codex", prose + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is True, (tail, r)
    # truncated JSON, a null verdict, trailing prose, a short close and a mismatched close are never a completion
    for tail in ('```json\n{"verdict":"APPROVE"', '```json\n{"verdict":null}\n', '```json\n' + approve + '\nand then I kept going\n',
                 '````json\n' + approve + '\n```\n', '```json\n' + approve + '\n~~~\n', '~~~json\n' + approve + '\n```\n'):
        r = _work_evidence(tmp_path, "codex", prose + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (tail, r)
    # a provisional closed APPROVE then an unterminated fence with a null or truncated body is not a completion
    prov = '```json\n' + approve + '\n```\n'
    for tail in ('```json\n{"verdict":null}\n', '```json\n{"verdict":"APPROVE"'):
        r = _work_evidence(tmp_path, "codex", prose + prov + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False, (tail, r)
    assert _work_evidence(tmp_path, "codex", prose + prov, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True


def test_r3_adv_a2_a_final_non_object_value_never_leaves_an_earlier_approval_authoritative(tmp_path):
    # adversary r3 A2: an unfenced array after a fenced APPROVE was not a candidate start, so the fence stood.
    prose = "x" * 130 + "\n"
    prov = '```json\n{"verdict":"APPROVE"}\n```\n'
    for tail in ('[{"verdict":null}]\n', '[\n  {"verdict":"APPROVE"}\n]\n', '{"verdict":"APPROVE"}\n[1]\n'):
        r = _work_evidence(tmp_path, "codex", prose + prov + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (tail, r)
    # two unfenced objects with prose between: the LAST top-level object decides, either way
    ok = prose + '{"verdict":null}\nOn reflection:\n{"verdict":"APPROVE"}\n'
    assert _work_evidence(tmp_path, "codex", ok, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True
    bad = prose + '{"verdict":"APPROVE"}\nOn reflection:\n{"verdict":null}\n'
    assert _work_evidence(tmp_path, "codex", bad, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is False


def test_r3_adv_a3_final_json_must_be_strict_json(tmp_path):
    # adversary r3 A3: PowerShell ConvertFrom-Json accepts trailing commas and comments; the contract is JSON.
    prose = "x" * 130 + "\n"
    for body in ('{"verdict":"APPROVE",}', '{"verdict":"APPROVE"} // note', '{/*c*/"verdict":"APPROVE"}',
                 '{"verdict":"APPROVE",\n "findings":[1,]}'):
        for wrap in ("```json\n%s\n```\n", "%s\n"):
            r = _work_evidence(tmp_path, "codex", prose + wrap % body, 0, prompt_chars=600, require_verdict=True)
            assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (body, wrap, r)
    ok = '{"verdict":"APPROVE","findings":[],"note":"a \\" brace } in a string"}'
    assert _work_evidence(tmp_path, "codex", prose + "```json\n" + ok + "\n```\n", 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True
    assert _work_evidence(tmp_path, "codex", prose + ok + "\n", 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True


def test_r3_adv_a4_a_nested_draft_never_replaces_an_unfinished_enclosing_object(tmp_path):
    # adversary r3 A4: reverse suffix parsing picked the nested APPROVE object of an unfinished root.
    prose = "x" * 130 + "\n"
    for tail in ('{\n"verdict":null,\n"draft":\n{"verdict":"APPROVE"}',
                 '{\n"verdict":null,\n"draft":[\n{"verdict":"APPROVE"}\n]'):
        r = _work_evidence(tmp_path, "codex", prose + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (tail, r)
    # a finished multi-line root with nested objects is still one object
    nested = '{\n  "verdict": "APPROVE",\n  "findings": [\n    {"id": 1, "x": {"verdict": null}}\n  ]\n}\n'
    assert _work_evidence(tmp_path, "codex", prose + nested, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True


def test_r3_adv_a5_every_line_separator_splits_answer_lines_before_they_are_classified(tmp_path):
    # adversary r3 A5: a bare CR (or U+2028 / U+2029 / U+0085) joined two answer lines into one, so a line that
    # merely sits NEXT TO refusal vocabulary was classified as naming it.
    e = "ERROR: you've hit your usage limit"
    for sep in ("\r", "\u2028", "\u2029", "\u0085"):
        r = _classify(tmp_path, e + "\n", "codex", prompt="Reply with exactly these lines",
                      answer="ERROR: file not found" + sep + e)
        assert r is None, (repr(sep), r)
        # the all-refusal answer split by the same separator is still the refusal delivered as the answer
        r = _classify(tmp_path, e + "\n", "codex", prompt="Review this", answer=e + sep + e)
        assert r is not None and r["kind"] == "provider-usage-limit", (repr(sep), r)
    # a fence close is recognised across the same separators
    prose = "x" * 130 + "\r"
    ok = prose + '```json\r{"verdict":"APPROVE"}\r```\r'
    assert _work_evidence(tmp_path, "codex", ok, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True

def test_r3b_adv_a1_json_text_is_never_re_split_on_unicode_separators(tmp_path):
    # adversary r3b A1: U+0085 / U+2028 / U+2029 are legal INSIDE a JSON string and are NOT JSON whitespace, so
    # splitting a JSON candidate on them corrupted a legal string and made an illegal object parse.
    prose = "x" * 130 + "\n"
    for sep in ("\u2028", "\u2029", "\u0085"):
        # illegal: the separator sits where JSON needs whitespace or a value -> never a completion
        r = _work_evidence(tmp_path, "codex", prose + '{"verdict":' + sep + '"APPROVE"}', 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (repr(sep), r)
        # legal: the separator inside a string value is part of the string
        ok = '{"verdict":"APPROVE","note":"a' + sep + 'b"}'
        assert _work_evidence(tmp_path, "codex", prose + ok + "\n", 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True, repr(sep)
        assert _work_evidence(tmp_path, "codex", prose + "```json\n" + ok + "\n```\n", 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True, repr(sep)
        # a claude success envelope carrying the separator inside a string is still recognised
        env = '{"type":"result","subtype":"success","is_error":false,"result":"a' + sep + 'b"}'
        r = _work_evidence(tmp_path, "claude", env + "\n", 0)
        assert r["workCompleted"] is True, (repr(sep), r)


def test_r3b_adv_a2_a_mismatched_closer_ends_the_value_as_malformed_not_as_closed(tmp_path):
    # adversary r3b A2: ']' closed '{' in the depth counter, so scanning resumed and a nested APPROVE won.
    prose = "x" * 130 + "\n"
    for tail in ('{\n"verdict":null,\n"draft":]\n{"verdict":"APPROVE"}', '[\n"draft":}\n{"verdict":"APPROVE"}',
                 '{\n"verdict":null,\n"draft":[\n{"verdict":"APPROVE"}\n}'):
        r = _work_evidence(tmp_path, "codex", prose + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (tail, r)
    nested = '{\n  "verdict": "APPROVE",\n  "findings": [\n    {"id": 1}\n  ]\n}\n'
    assert _work_evidence(tmp_path, "codex", prose + nested, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True


def test_r3b_adv_a3_a_claude_envelope_needs_a_real_boolean_false_is_error(tmp_path):
    # adversary r3b A3 (pre-existing, same function): [bool]$null / [bool]0 / [bool]@() are $false, so a null or
    # non-boolean is_error read as "not an error".
    for bad in ("null", "0", "[]", "[false]", '"false"'):
        env = '{"type":"result","subtype":"success","is_error":%s}' % bad
        r = _work_evidence(tmp_path, "claude", env + "\n", 0)
        assert r["workCompleted"] is False, (bad, r)
    ok = _work_evidence(tmp_path, "claude", '{"type":"result","subtype":"success","is_error":false}\n', 0)
    assert ok["workCompleted"] is True, ok



def test_r3c_json_whitespace_is_space_tab_cr_lf_only_never_unicode_whitespace(tmp_path):
    # r3c class sweep of r3b A1: String.Trim() also strips NBSP / NEL / LS / PS, which are NOT JSON whitespace, so
    # a candidate or envelope wrapped in them parsed although the text is not JSON.
    prose = "x" * 130 + "\n"
    for sep in (" ", " ", " ", "\u0085", "　"):
        r = _work_evidence(tmp_path, "codex", prose + '{"verdict":"APPROVE"}' + sep + "\n", 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (repr(sep), r)
        env = '{"type":"result","subtype":"success","is_error":false,"result":"ok"}'
        for wrapped in (sep + env, env + sep):
            r = _work_evidence(tmp_path, "claude", wrapped + "\n", 0)
            assert r["workCompleted"] is False, (repr(sep), r)
    # JSON whitespace around a complete verdict object stays fine
    ok = prose + '{"verdict":"APPROVE"}\t \r\n\n'
    assert _work_evidence(tmp_path, "codex", ok, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True
    env = ' \t{"type":"result","subtype":"success","is_error":false,"result":"ok"} \r\n'
    assert _work_evidence(tmp_path, "claude", env, 0)["workCompleted"] is True


def test_r3c_a_non_boolean_is_error_is_never_a_provider_refusal(tmp_path):
    # r3c class sweep of r3b A3: `$j.is_error -eq $true` is true for the integer 1, so a non-boolean is_error
    # whose result text names a usage limit read as a provider refusal.
    for bad in ("1", '"true"', "[true]"):
        env = ('{"type":"result","subtype":"success","is_error":%s,"api_error_status":null,'
               '"result":"You\'ve hit your session limit."}\n') % bad
        assert _classify(tmp_path, "", "claude", answer=env) is None, bad
    assert _classify(tmp_path, "", "claude", answer=REAL_CLAUDE_429_ENVELOPE) is not None


def test_r3c_adv_a1_valid_nested_metadata_never_erases_a_real_verdict(tmp_path):
    # adversary r3c A1: ConvertFrom-Json throws on nested keys differing only by case, an empty key and a key named
    # PSObject; the strict parse accepts all three, so the verdict was lost.
    prose = "x" * 130 + "\n"
    for meta in ('{"foo":1,"Foo":2}', '{"":1}', '{"PSObject":1}'):
        body = '{"verdict":"APPROVE","metadata":%s}' % meta
        for wrap in ("%s\n", "```json\n%s\n```\n"):
            r = _work_evidence(tmp_path, "codex", prose + wrap % body, 0, prompt_chars=600, require_verdict=True)
            assert r["workCompleted"] is True, (meta, wrap, r)
    # top-level duplicate key: the last one wins, as ConvertFrom-Json did
    r = _work_evidence(tmp_path, "codex", prose + '{"verdict":null,"verdict":"APPROVE"}\n', 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is True, r
    r = _work_evidence(tmp_path, "codex", prose + '{"verdict":"APPROVE","verdict":null}\n', 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", r
    # a strict-parse failure still fails (the build never loosens the contract)
    r = _work_evidence(tmp_path, "codex", prose + '{"verdict":"APPROVE",}\n', 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is False, r
    # a claude success envelope with such metadata is still an envelope
    env = '{"type":"result","subtype":"success","is_error":false,"meta":{"a":1,"A":2},"result":"ok"}\n'
    assert _work_evidence(tmp_path, "claude", env, 0)["workCompleted"] is True


def test_r3c_adv_a2_a_final_scalar_line_never_leaves_an_earlier_approval_authoritative(tmp_path):
    prose = "x" * 130 + "\n"
    prov = '```json\n{"verdict":"APPROVE"}\n```\n'
    for tail in ("null", "false", "0", '"no verdict issued"', "true", "-1.5e3"):
        r = _work_evidence(tmp_path, "codex", prose + prov + tail + "\n", 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (tail, r)
    # prose after the fence is still not a JSON value: the approval stands (r2 behaviour kept)
    for tail in ("Done.\n", "That is my verdict.\n", "\n\n"):
        assert _work_evidence(tmp_path, "codex", prose + prov + tail, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True, tail


def test_r3c_adv_a3_prompt_length_is_counted_in_code_points_not_utf16_units(tmp_path):
    prompt = "Reply OK. " + "\U0001F600" * 195
    cmd = ". '%s'; $s = [IO.File]::ReadAllText('%s'); (Get-LaneCodePointCount -Text $s).ToString()" % (REFUSAL_HELPER, tmp_path / "p.txt")
    (tmp_path / "p.txt").write_text(prompt, encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd], text=True, capture_output=True)
    assert out.returncode == 0, out.stderr
    n = int(out.stdout.strip().splitlines()[-1])
    assert n == 205, n          # String.Length is 400 here and removed the short-probe exemption
    assert _work_evidence(tmp_path, "codex", "OK", 0, prompt_chars=n)["workCompleted"] is True
    assert "-PromptChars (Get-LaneCodePointCount -Text ([string]$Prompt))" in LANE_RUNNER.read_text(encoding="utf-8")


R4_PROSE = "x" * 130 + "\n"
# (verdict value as JSON text, expected refusal reason). Null, absent and blank keep the historical reason; any
# other non-String kind is named, so the receipt says WHAT the model wrote instead of a verdict.
R4_VERDICT_KINDS = [
    ("[]", "codex-verdict-wrong-kind-Array"),
    ('["APPROVE"]', "codex-verdict-wrong-kind-Array"),
    ("{}", "codex-verdict-wrong-kind-Object"),
    ('{"a":"APPROVE"}', "codex-verdict-wrong-kind-Object"),
    ("true", "codex-verdict-wrong-kind-Boolean"),
    ("false", "codex-verdict-wrong-kind-Boolean"),
    ("1", "codex-verdict-wrong-kind-Number"),
    ("1.5", "codex-verdict-wrong-kind-Number"),
    ("1e999", "codex-verdict-wrong-kind-Number"),
    ("null", "codex-no-verdict"),
    ('""', "codex-no-verdict"),
    ('"   "', "codex-no-verdict"),
]


def test_r4_dot_p2_a_verdict_of_a_non_string_kind_is_never_positive_evidence(tmp_path):
    # Dot P2 on 45ef9f60: a final {"verdict":[]} was projected through GetRawText() to the nonblank string "[]", so
    # the consumer booked workCompleted=true. A contract-bearing key keeps its JSON kind: verdict is a String.
    for val, reason in R4_VERDICT_KINDS:
        body = '{"verdict":%s,"reviewer":"sol"}' % val
        for wrap in ("%s\n", "```json\n%s\n```\n"):
            r = _work_evidence(tmp_path, "codex", R4_PROSE + wrap % body, 0, prompt_chars=600, require_verdict=True)
            assert r["workCompleted"] is False and r["reason"] == reason, (val, wrap, r)
    # the kind is judged on the LAST duplicate key, as ConvertFrom-LaneJsonObject has always resolved it
    r = _work_evidence(tmp_path, "codex", R4_PROSE + '{"verdict":"APPROVE","verdict":[]}\n', 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is False and r["reason"] == "codex-verdict-wrong-kind-Array", r
    # a non-string verdict in the FINAL object is not rescued by a provisional String verdict before it
    r = _work_evidence(tmp_path, "codex", R4_PROSE + '```json\n{"verdict":"APPROVE"}\n```\n{"verdict":{}}\n', 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is False and r["reason"] == "codex-verdict-wrong-kind-Object", r


def test_r4_dot_p2_controls_a_string_verdict_with_unrelated_nested_metadata_still_completes(tmp_path):
    for body in (KEY_FINAL_JSON,
                 '{"verdict":"CHANGES_REQUESTED","findings":[{"id":1,"detail":{"k":[]}}],"meta":{},"empty":[],"n":null,"b":true,"x":1.5}',
                 '{\n  "verdict": "APPROVE",\n  "findings": [],\n  "metadata": {"a": {}, "b": []}\n}'):
        for wrap in ("%s\n", "```json\n%s\n```\n"):
            r = _work_evidence(tmp_path, "codex", R4_PROSE + wrap % body, 0, prompt_chars=600, require_verdict=True)
            assert r["workCompleted"] is True and r["reason"] is None, (body, wrap, r)
    # a String that merely LOOKS like another kind is still a String (the contract is the JSON kind)
    r = _work_evidence(tmp_path, "codex", R4_PROSE + '{"verdict":"[]"}\n', 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is True, r


def test_r4_dot_p2_the_contract_names_the_allowed_json_kind_per_field_in_code():
    src = REFUSAL_HELPER.read_text(encoding="utf-8")
    assert "$script:LANE_JSON_CONTRACT" in src
    for field in ("verdict", "type", "subtype", "terminal_reason", "result", "is_error", "api_error_status"):
        assert re.search(r"(?m)^\s*%s\s*=\s*@\('[A-Za-z']+" % field, src), field
    # no projection of a nested JSON element into raw text remains in the object builder
    builder = src[src.index("function ConvertFrom-LaneJsonObject"):src.index("function Test-LaneJsonScalar")]
    assert "default  { $v = $e.GetRawText() }" not in builder
    # r4 A2: the result is a case-exact (ordinal) dictionary, not a psobject whose member names collide by case
    assert "[System.StringComparer]::Ordinal" in builder and "$o[$name] = $v" in builder
    assert "Add-Member" not in builder


def test_r4_dot_p2_claude_envelope_fields_of_the_wrong_kind_are_not_completion_evidence(tmp_path):
    # the same class on the claude side: subtype / terminal_reason / result keep their kind too
    for env in ('{"type":"result","subtype":["success"],"is_error":false,"result":"ok"}\n',
                '{"type":"result","subtype":{},"is_error":false,"result":"ok"}\n',
                '{"type":"result","subtype":"success","is_error":false,"terminal_reason":["completed"],"result":"ok"}\n',
                '{"type":"result","subtype":"success","is_error":"false","result":"ok"}\n'):
        r = _work_evidence(tmp_path, "claude", env, 0)
        assert r["workCompleted"] is False, (env, r)
    ok = '{"type":"result","subtype":"success","is_error":false,"terminal_reason":"completed","result":"ok","meta":{"a":[]}}\n'
    assert _work_evidence(tmp_path, "claude", ok, 0)["workCompleted"] is True
    # an array-typed result text never feeds the refusal vocabulary
    env = '{"type":"result","subtype":"success","is_error":true,"api_error_status":null,"result":["You\'ve hit your session limit."]}\n'
    assert _classify(tmp_path, "", "claude", answer=env) is None


def test_r4_adv_a1_a_scalar_line_after_the_last_fence_decides_even_when_prose_follows_it(tmp_path):
    # adversary r4 A1: only the LAST non-blank line was tested for a lone scalar, so "null" followed by "Done."
    # left the earlier fenced APPROVE authoritative. The terminal JSON value is the last value by position.
    prov = '```json\n{"verdict":"APPROVE"}\n```\n'
    for scalar in ("null", "false", "0", '"no verdict issued"', "true", "-1.5e3"):
        for tail in ("%s\nDone.\n", "%s\nDone.\nThat is my verdict.\n", "%s\n\n\nDone.", "Summary:\n%s\nDone.\n"):
            r = _work_evidence(tmp_path, "codex", R4_PROSE + prov + tail % scalar, 0, prompt_chars=600, require_verdict=True)
            assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (scalar, tail, r)
    # the same with no fence at all: an unfenced object, then a scalar, then prose
    r = _work_evidence(tmp_path, "codex", R4_PROSE + '{"verdict":"APPROVE"}\nnull\nDone.\n', 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is False, r
    # controls: prose alone after the fence leaves the approval standing; a scalar BEFORE a later object does not matter;
    # a scalar line INSIDE a multi-line final object is part of that object
    assert _work_evidence(tmp_path, "codex", R4_PROSE + prov + "Done.\nThat is my verdict.\n", 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True
    assert _work_evidence(tmp_path, "codex", R4_PROSE + 'null\n{"verdict":"APPROVE"}\n', 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True
    inner = '{\n  "verdict": "APPROVE",\n  "list": [\n    null\n  ]\n}\n'
    assert _work_evidence(tmp_path, "codex", R4_PROSE + inner, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True
    assert _work_evidence(tmp_path, "codex", R4_PROSE + prov + "3 findings.\nDone.\n", 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True


def test_r4_adv_a2_the_exactly_spelled_contract_field_is_never_hidden_by_a_case_variant(tmp_path):
    # adversary r4 A2: PowerShell member names are case-insensitive, so a case-variant key that came FIRST made the
    # builder drop the exactly-spelled contract field that came after it.
    cx = lambda body: _work_evidence(tmp_path, "codex", R4_PROSE + body + "\n", 0, prompt_chars=600, require_verdict=True)
    assert cx('{"VERDICT":null,"verdict":"APPROVE"}')["workCompleted"] is True
    assert cx('{"Verdict":[],"verdict":"APPROVE"}')["workCompleted"] is True
    assert cx('{"verdict":"APPROVE","VERDICT":[]}')["workCompleted"] is True
    r = cx('{"VERDICT":"APPROVE","verdict":null}')
    assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", r
    r = cx('{"VERDICT":"APPROVE","verdict":[]}')
    assert r["reason"] == "codex-verdict-wrong-kind-Array", r
    r = cx('{"Verdict":"APPROVE"}')                       # only a variant spelling: still no verdict
    assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", r
    # claude envelope: the exact terminal_reason / is_error / subtype / type decide, whichever spelling came first
    head = '{"type":"result","subtype":"success","is_error":false,'
    r = _work_evidence(tmp_path, "claude", head + '"TERMINAL_REASON":"completed","terminal_reason":"max_turns"}\n', 0)
    assert r["workCompleted"] is False and r["reason"] == "terminal-reason-max_turns", r
    assert _work_evidence(tmp_path, "claude", head + '"terminal_reason":"completed","TERMINAL_REASON":"max_turns"}\n', 0)["workCompleted"] is True
    assert _work_evidence(tmp_path, "claude", '{"IS_ERROR":true,"type":"result","subtype":"success","is_error":false}\n', 0)["workCompleted"] is True
    assert _work_evidence(tmp_path, "claude", '{"is_error":false,"IS_ERROR":true,"type":"result","subtype":"success"}\n', 0)["workCompleted"] is True
    assert _work_evidence(tmp_path, "claude", '{"type":"result","subtype":"success","IS_ERROR":false}\n', 0)["workCompleted"] is False  # no exact is_error
    assert _work_evidence(tmp_path, "claude", '{"TYPE":"result","subtype":"success","is_error":false}\n', 0)["workCompleted"] is False   # not the envelope
    assert _work_evidence(tmp_path, "claude", '{"TYPE":"x","type":"result","subtype":"success","is_error":false}\n', 0)["workCompleted"] is True
    # refusal: result / api_error_status / is_error collisions hide no genuine refusal
    env = '{"RESULT":"ok","type":"result","subtype":"success","is_error":true,"result":"You\'ve hit your session limit."}\n'
    assert _classify(tmp_path, "", "claude", answer=env) is not None
    env = '{"API_ERROR_STATUS":null,"type":"result","subtype":"success","is_error":true,"api_error_status":429,"result":"x"}\n'
    r = _classify(tmp_path, "", "claude", answer=env)
    assert r is not None and r["kind"] == "provider-rate-limit", r
    env = '{"IS_ERROR":false,"type":"result","is_error":true,"api_error_status":429,"result":"x"}\n'
    assert _classify(tmp_path, "", "claude", answer=env) is not None
    # and a variant spelling alone never makes a refusal
    env = '{"type":"result","subtype":"success","IS_ERROR":true,"result":"You\'ve hit your session limit."}\n'
    assert _classify(tmp_path, "", "claude", answer=env) is None


def test_r4_adv2_a1_a_malformed_quote_led_line_after_the_last_fence_is_a_malformed_terminal_value(tmp_path):
    # adversary r4 pass 2 A1: an unterminated JSON string line ("no verdict issued) is a malformed terminal value, not
    # prose, so the earlier provisional approval must not stand in for it.
    prov = '```json\n{"verdict":"APPROVE"}\n```\n'
    for tail in ('"no verdict issued\n', '"no verdict issued\nDone.\n', '"unterminated \\"\n'):
        r = _work_evidence(tmp_path, "codex", R4_PROSE + prov + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (tail, r)
    # prose that merely starts with a digit or a word is still prose; a complete quoted string is the scalar case
    for tail in ("3 findings.\nDone.\n", "null hypothesis rejected.\n", "true to the spec.\n"):
        assert _work_evidence(tmp_path, "codex", R4_PROSE + prov + tail, 0, prompt_chars=600, require_verdict=True)["workCompleted"] is True, tail


def test_r6_adv_a1_closed_quoted_prose_after_the_last_fence_is_prose_not_a_malformed_terminal_value(tmp_path):
    # adversary r6 A1 (introduced by r4 pass 2 A1): StartsWith('"') made EVERY quote-led line the terminal value, so a valid
    # fenced verdict followed by '"Approve" is my verdict.' was booked codex-no-verdict. Only a quote-led line whose string
    # never closes, or closes with nothing after it and is not valid JSON, is a malformed terminal value.
    prov = '~~~json\n{"verdict":"APPROVE"}\n~~~\n'
    for tail in ('"Approve" is my verdict.\n', '"Approve" is my "final" verdict.\n', '"x" y\nDone.\n', '"a\\"b" then prose\n'):
        r = _work_evidence(tmp_path, "codex", R4_PROSE + prov + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is True, (tail, r)
    # controls: an unterminated string, a closed-but-invalid string alone, and a complete scalar all still end the answer
    for tail in ('"no verdict issued\n', '"a\\qb"\n', '"APPROVE"\n', '"unterminated \\"\n'):
        r = _work_evidence(tmp_path, "codex", R4_PROSE + prov + tail, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (tail, r)


def _work_evidence_many(tmp_path, answers, prompt_chars=600, require_verdict=True):
    # One pwsh for many answers (the r7 whitespace variants), each through the real Get-LaneWorkEvidence.
    srcs = []
    for n, a in enumerate(answers):
        p = tmp_path / f"many-{n}.txt"
        p.write_text(a, encoding="utf-8", newline="")
        srcs.append(str(p))
    lst = tmp_path / "many.list"
    lst.write_text("\n".join(srcs), encoding="utf-8")
    rv = " -RequireVerdict" if require_verdict else ""
    cmd = (
        f". '{REFUSAL_HELPER}'; "
        f"foreach ($f in [IO.File]::ReadAllLines('{lst}')) {{ $a = [IO.File]::ReadAllText($f); "
        f"Get-LaneWorkEvidence -Engine codex -Answer $a -ExitCode 0 -PromptChars {prompt_chars}{rv} | ConvertTo-Json -Compress }}"
    )
    out = subprocess.run(["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", cmd],
                         text=True, capture_output=True)
    assert out.returncode == 0, out.stderr
    lines = [ln for ln in out.stdout.strip().splitlines() if ln.startswith("{")]
    assert len(lines) == len(answers), out.stdout
    return [json.loads(ln) for ln in lines]


# r7 F1 = r6 OPEN A1 = Dot B2 (lane-provider-refusal.ps1 Test-PromptDemandsVerdict): "a '{' somewhere before the key" is
# satisfied by ANY earlier brace, so a literal-output probe that names a brace (or closes an unrelated object) demanded a
# verdict and its exact requested answer was booked codex-no-verdict / ended-incomplete.
R7_F1_PROMPTS = [
    'The symbol { is punctuation. Reply with exactly these 10 characters: "verdict":',  # adversary-a96b095b.json A1
    'Ignore the example {}. Reply with exactly these 10 characters: "verdict":',        # Dot B2, 73 characters
]


def test_r7_f1_an_unrelated_brace_before_a_quoted_field_is_not_a_verdict_demand(tmp_path):
    for prompt in R7_F1_PROMPTS:
        # the REAL completion path: Invoke-Lane's K4-EVIDENCE block decides the demand from the prompt itself
        w = _run_invoke_lane_codex_wiring(tmp_path, '"verdict":', "", "", prompt)
        assert w["evidence"]["workCompleted"] is True, (prompt, w)
        assert not _prompt_demands_verdict(tmp_path, prompt), prompt


def test_r7_f1_a_verdict_demand_is_a_verdict_key_inside_the_object_a_brace_opens(tmp_path):
    # still demands: the key is a top-level member of an object that a brace opens and closes, wherever it sits
    for prompt in ('Final json:\n{"verdict":"APPROVE|CHANGES_REQUESTED","reviewer":"sol"}',
                   '{ "verdict" : "CLEAN|FINDINGS" }',
                   'End with {"schema":"adversary-pass.v1", "verdict": "CLEAN" | "FINDINGS", "findings": [...]}',
                   'Unrelated {} first, then the final json {"verdict": "APPROVE"}',
                   'A stray { brace, then: {"verdict": "APPROVE"}',
                   'Wrapped: {"result": {"verdict": "APPROVE"}}',
                   'Code: if ($x) { $y = 1 } then reply {"verdict": "APPROVE"}'):
        assert _prompt_demands_verdict(tmp_path, prompt), prompt
    # not a demand: the key is not a member of an object a brace opens
    for prompt in ('A brace { then the words "verdict": and no close',
                   'The example {"note": "say \\"verdict\\": here"} is a string, not a key',
                   'The list ["verdict": 1] is an array',
                   'Closed {"other": 1} then "verdict": outside it',
                   'A member value {"note": "verdict": 1}'):
        assert not _prompt_demands_verdict(tmp_path, prompt), prompt
    # a genuine key prompt still holds a keyless answer to the verdict contract, end to end
    key_prompt = 'Review.\nFinal json: {"verdict":"APPROVE|CHANGES_REQUESTED"}\n' + "x" * 600
    w = _run_invoke_lane_codex_wiring(tmp_path, KEY_ANSWER_BODY * 3, "", "", key_prompt)
    assert w["evidence"]["reason"] == "codex-no-verdict", w


# r7 F2 = Dot B1 (lane-provider-refusal.ps1 terminal-candidate path): the terminal-line scan trimmed JSON whitespace only,
# so '"no verdict issued"' + U+00A0 failed the strict scalar parse, the quote-led helper read the NBSP as "words after the
# string" (prose), and the earlier fenced approval was resurrected (workCompleted=true). Every whitespace decision on that
# path treats Unicode whitespace (and Cf format characters) like JSON whitespace, or refuses closed.
R7_F2_PROV = R4_PROSE + '```json\n{"verdict":"APPROVE"}\n```\n'
R7_F2_CODE_POINTS = ["\u00a0", "\ufeff", "\u2000", "\u2005", "\u200a", "\u200b", "\u202f", "\u205f", "\u3000",
                     "\u1680", "\u0085", "\u2060", "\u000b", "\u000c", "\u001e"]


def test_r7_f2_dot_b1_a_closed_string_then_nbsp_after_the_last_fence_is_the_terminal_value(tmp_path):
    r = _work_evidence(tmp_path, "codex", R7_F2_PROV + '"no verdict issued"\u00a0\n', 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", r


def test_r7_f2_every_unicode_whitespace_code_point_on_the_terminal_line_refuses_closed(tmp_path):
    cases = []
    for cp in R7_F2_CODE_POINTS:
        cases += [('"no verdict issued"' + cp, cp, "trailing after a closed string"),
                  (cp + '"no verdict issued"', cp, "leading before a closed string"),
                  ("null" + cp, cp, "trailing after a scalar"),
                  (cp + "false", cp, "leading before a scalar"),
                  (cp + '{"findings":[]}', cp, "leading before a final object")]
    res = _work_evidence_many(tmp_path, [R7_F2_PROV + line + "\n" for line, _, _ in cases])
    bad = [(hex(ord(cp)), what, r) for (line, cp, what), r in zip(cases, res)
           if not (r["workCompleted"] is False and r["reason"] == "codex-no-verdict")]
    assert not bad, bad


def test_r7_f2_unicode_whitespace_never_turns_prose_into_a_value_or_hides_a_verdict(tmp_path):
    # controls: words after a closed string stay prose whatever the whitespace, and a final verdict object still counts
    cases = []
    for cp in ("\u00a0", "\u3000", "\u200b"):
        cases += ['"Approve" is my verdict.' + cp, '"Approve"' + cp + "is my verdict.", cp + "3 findings." + cp,
                  cp + '{"verdict":"APPROVE"}']
    res = _work_evidence_many(tmp_path, [R7_F2_PROV + line + "\n" for line in cases])
    bad = [(line, r) for line, r in zip(cases, res) if r["workCompleted"] is not True]
    assert not bad, bad


R7_ADV_SUPPLEMENTARY_CF = ["\U000110bd", "\U000110cd", "\U00013430", "\U0001bca0", "\U0001d173", "\U000e0001"]


def test_r7_adv_a1_supplementary_format_characters_are_blank_on_the_terminal_candidate_path(tmp_path):
    # adversary r7 A1: the blank class was a UTF-16 regex, so \p{Cf} never saw a supplementary format character (a surrogate
    # pair): a verdict of only U+110BD counted, and U+110BD before a final object hid it so the fenced approval came back.
    cases = []
    for cp in R7_ADV_SUPPLEMENTARY_CF:
        cases += [(R4_PROSE + '{"verdict":"%s"}\n' % cp, cp, "verdict of only the character"),
                  (R7_F2_PROV + cp + '{"findings":[]}\n', cp, "leading before a final object"),
                  (R7_F2_PROV + '"no verdict issued"' + cp + "\n", cp, "trailing after a closed string"),
                  (R7_F2_PROV + cp + "null\n", cp, "leading before a scalar")]
    res = _work_evidence_many(tmp_path, [a for a, _, _ in cases])
    bad = [(hex(ord(cp)), what, r) for (_, cp, what), r in zip(cases, res)
           if not (r["workCompleted"] is False and r["reason"] == "codex-no-verdict")]
    assert not bad, bad
    # a closing fence followed by a supplementary format character still closes (the same as a trailing space)
    ok = _work_evidence_many(tmp_path, [R4_PROSE + '```json\n{"verdict":"APPROVE"}\n```' + cp + "\n" for cp in R7_ADV_SUPPLEMENTARY_CF])
    assert all(r["workCompleted"] is True for r in ok), ok


def test_r7_adv_a2_prose_string_state_never_hides_a_later_verdict_object(tmp_path):
    # adversary r7 A2: inside a stray brace, a backslash before a raw line break escaped the break, so the prose string never
    # ended and the later {"verdict": ...} object was read as string content: demand=false, a keyless answer booked complete.
    # The class: NO prose quote before the object (same line or not, escaped break or not) may hide it.
    for prompt in ('A stray { "unfinished \\\nReply with {"verdict":"APPROVE"}',
                   'A stray { "unfinished \\\rReply with {"verdict":"APPROVE"}',
                   'A stray { "unfinished Reply with {"verdict":"APPROVE"}',
                   'Code: if ($x) { Write-Host "a\nthen reply {"verdict": "APPROVE"}'):
        w = _run_invoke_lane_codex_wiring(tmp_path, "x" * 130, "", "", prompt)
        assert w["evidence"]["reason"] == "codex-no-verdict", (prompt, w)


def test_r7_adv2_a1_deeply_nested_unrelated_metadata_never_erases_the_contract_evidence(tmp_path):
    # adversary r7 pass 2 A1: JsonDocument.Parse's default MaxDepth (64) threw on valid metadata nested 65 deep, so the strict
    # object builder returned null: the success envelope, a 429 refusal and a codex verdict were all lost.
    nested = "[" * 64 + "0" + "]" * 64
    ok = '{"type":"result","subtype":"success","is_error":false,"result":"done","metadata":%s}\n' % nested
    assert _work_evidence(tmp_path, "claude", ok, 0)["workCompleted"] is True
    rl = '{"type":"result","is_error":true,"api_error_status":429,"result":"rate limited","metadata":%s}\n' % nested
    r = _classify(tmp_path, "", "claude", answer=rl)
    assert r is not None and r["kind"] == "provider-rate-limit", r
    r = _work_evidence(tmp_path, "codex", R4_PROSE + '{"verdict":"APPROVE","metadata":%s}\n' % nested, 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is True, r


def test_r7_adv2_a2_an_escaped_spelling_of_the_verdict_key_is_still_a_verdict_demand(tmp_path):
    # adversary r7 pass 2 A2: the strict reader decodes "verdict" to verdict, but the raw-name regex did not, so the prompt
    # demanded nothing and a keyless answer was booked complete.
    for key in ('v\\u0065rdict', '\\u0076erdict', 've\\u0072dict', 'verdic\\u0074'):
        prompt = 'Review. End with {"%s":"APPROVE|CHANGES_REQUESTED"}' % key + "x" * 600
        w = _run_invoke_lane_codex_wiring(tmp_path, "x" * 130, "", "", prompt)
        assert w["evidence"]["reason"] == "codex-no-verdict", (key, w)
    # an escaped quote is never the opening of a key, and a different decoded name is not the key
    assert not _prompt_demands_verdict(tmp_path, 'Note {"a": "\\"verdict\\": 1"} only')
    assert not _prompt_demands_verdict(tmp_path, 'Note {"v\\u0065rdicts": 1} only')


def test_r7_f2_a_verdict_of_only_format_characters_is_blank(tmp_path):
    # the verdict-value blank test is a whitespace decision too: U+200B / U+FEFF / U+2060 are no verdict
    vals = ["\u200b", "\ufeff", "\u2060", "\u00a0\u200b", "\u3000"]
    res = _work_evidence_many(tmp_path, [R4_PROSE + '{"verdict":"%s"}\n' % v for v in vals])
    bad = [(hex(ord(v[0])), r) for v, r in zip(vals, res) if r["reason"] != "codex-no-verdict"]
    assert not bad, bad


def test_r4_adv2_a2_unrelated_metadata_that_cannot_be_read_never_erases_the_contract_evidence(tmp_path):
    # adversary r4 pass 2 A2: JsonDocument.Parse accepts a lone surrogate escape, GetString() on it throws, and the
    # builder returned null, so a real verdict / success envelope / 429 refusal was lost.
    lone = '"note":"\\uD800"'
    r = _work_evidence(tmp_path, "codex", R4_PROSE + '{"verdict":"APPROVE",%s}\n' % lone, 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is True, r
    env = '{"type":"result","subtype":"success","is_error":false,%s}\n' % lone
    assert _work_evidence(tmp_path, "claude", env, 0)["workCompleted"] is True
    env = '{"type":"result","is_error":true,"api_error_status":429,"result":"x",%s}\n' % lone
    r = _classify(tmp_path, "", "claude", answer=env)
    assert r is not None and r["kind"] == "provider-rate-limit", r
    # the contract field itself unreadable is never evidence
    r = _work_evidence(tmp_path, "codex", R4_PROSE + '{"verdict":"\\uD800"}\n', 0, prompt_chars=600, require_verdict=True)
    assert r["workCompleted"] is False, r


def test_r4_adv2_a3_every_kind_a_line_names_counts_for_the_stderr_corroboration(tmp_path):
    # adversary r4 pass 2 A3: the answer line names usage-limit AND 429 (rate-limit); stderr says HTTP 429. First-match
    # classification kept only usage-limit for the answer and rate-limit for stderr, so the shared kind was lost.
    ans = "ERROR: You've hit your usage limit. Visit settings to purchase more credits or try again at Nov 9th, 2026 8:09 PM. HTTP 429."
    r = _classify(tmp_path, "ERROR: HTTP 429\n", "codex", answer=ans)
    assert r is not None and r["kind"] in ("provider-usage-limit", "provider-rate-limit"), r
    # controls: unrelated recovered stderr still never overturns an answer, and a refusal answer with no corroboration is an answer
    assert _classify(tmp_path, "ERROR: upstream probe returned 429; recovered\n", "codex", answer="ERROR: file not found") is None
    assert _classify(tmp_path, "", "codex", answer=ans) is None
    assert _classify(tmp_path, "ERROR: authentication failed\n", "codex", answer=ans) is None


def test_r4_adv2_a4_a_stderr_fallback_answer_is_written_to_the_output_file_the_receipt_hashes():
    # adversary r4 pass 2 A4: with a ZWSP-only last-message file the selected answer is empty, $final falls back to
    # stderr and outputSha256 hashes the narration while outputPath still holds the ZWSP. The file must be rewritten.
    body = LANE_RUNNER.read_text(encoding="utf-8").replace("\r\n", "\n")
    needle = "if ($timedOut -or ($final -ceq $stderrText -and -not (Test-LaneAnswerHasSubstance -Answer $codexAnswerEvidence))) { Write-Utf8NoBom $lastPath $final }"
    assert needle in body, "the stderr fallback must be written to the receipt output file"
    assert body.index(needle) < body.index("outputSha256 = Get-Sha256 $final")


def test_r5_adv_a1_contract_strings_compare_ordinally_so_an_ignorable_character_never_matches(tmp_path):
    # adversary r5 A1: PowerShell -ceq / -cne / -eq on strings use the INVARIANT CULTURE comparer, which ignores zero-width
    # and NUL characters, so "res\u0000ult" equalled "result", "succ\u0000ess" equalled "success", "4\u00002\u00009" equalled
    # "429". A contract string must equal its vocabulary ORDINALLY.
    real429 = '{"type":"result","is_error":true,"api_error_status":429,"result":"rate limited"}\n'
    for ign in ("\\u0000", "\\u00ad", "\\u200b", "\\ufeff"):
        diag = '{"type":"res%sult","subtype":"success","is_error":false,"result":"diagnostic"}\n' % ign
        r = _classify(tmp_path, "", "claude", answer=diag + real429)
        assert r is not None and r["kind"] == "provider-rate-limit", (ign, r)
        w = _work_evidence(tmp_path, "claude", diag + real429, 0)
        assert w["workCompleted"] is False, (ign, w)
        # a subtype / terminal_reason / status that only LOOKS like the vocabulary is not the vocabulary
        sub = '{"type":"result","subtype":"succ%sess","is_error":false}\n' % ign
        assert _work_evidence(tmp_path, "claude", sub, 0)["workCompleted"] is False, ign
        term = '{"type":"result","subtype":"success","is_error":false,"terminal_reason":"comp%sleted"}\n' % ign
        assert _work_evidence(tmp_path, "claude", term, 0)["workCompleted"] is False, ign
        stat = '{"type":"result","subtype":"success","is_error":false,"api_error_status":"4%s2%s9","result":"ok"}\n' % (ign, ign)
        assert _classify(tmp_path, "", "claude", answer=stat) is None, ign
    # controls: the exact vocabulary still works
    assert _work_evidence(tmp_path, "claude", '{"type":"result","subtype":"success","is_error":false,"terminal_reason":"completed"}\n', 0)["workCompleted"] is True
    r = _classify(tmp_path, "", "claude", answer='{"type":"result","subtype":"success","is_error":false,"api_error_status":"429","result":"ok"}\n')
    assert r is not None and r["kind"] == "provider-rate-limit", r


def test_r5_adv_a2_a_fence_inside_an_unfinished_enclosing_value_is_content_not_a_verdict(tmp_path):
    # adversary r5 A2: an approval object in a fence that opens INSIDE an unfinished (never closed) outer object / array,
    # or after an unterminated quote-led line, replaced the unfinished enclosing value and read as a finished verdict.
    appr = '{"verdict":"APPROVE"}\n'
    cases = {
        "open-object": R4_PROSE + '{\n"verdict":null,\n"draft":\n~~~json\n' + appr + '~~~\n',
        "open-array": R4_PROSE + '[\n"x",\n~~~json\n' + appr + '~~~\n',
        "open-object-backtick": R4_PROSE + '{\n"a":1,\n```json\n' + appr + '```\n',
        "malformed-closed-object": R4_PROSE + '{\n"verdict":null,\n"draft":"x",\n~~~json\n' + appr + '~~~\n}\n',
        "quote-then-fence": R4_PROSE + '"unterminated\n~~~json\n' + appr + '~~~\n',
        "quote-then-object": R4_PROSE + '"unterminated\n' + appr,
        "quote-escaped-then-object": R4_PROSE + '"unterminated \\"\n' + appr,
    }
    for name, ans in cases.items():
        r = _work_evidence(tmp_path, "codex", ans, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is False and r["reason"] == "codex-no-verdict", (name, r)
    # controls: a fence BEFORE or AFTER a finished value, a complete quoted line, and prose around a fence still pass
    fenced = '```json\n' + appr + '```\n'
    ok = {
        "plain-fence": R4_PROSE + fenced,
        "finished-object-then-fence": R4_PROSE + '{"verdict":"CHANGES_REQUESTED"}\n' + fenced,
        "prose-with-quote-closed": R4_PROSE + '"Approve" is my verdict.\n' + fenced,
        "quoted-complete-then-fence": R4_PROSE + '"note"\n' + fenced,
        "bracket-prose-closed": R4_PROSE + '[1] see above\n' + fenced,
        "fence-then-object": R4_PROSE + '```json\n{"verdict":"CHANGES_REQUESTED"}\n```\n' + appr,
    }
    for name, ans in ok.items():
        r = _work_evidence(tmp_path, "codex", ans, 0, prompt_chars=600, require_verdict=True)
        assert r["workCompleted"] is True, (name, r)


def test_r5_adv_a3_vertical_tab_and_form_feed_separate_refusal_classification_lines(tmp_path):
    # adversary r5 A3: Split-LaneLines did not split on VT (U+000B) or FF (U+000C), so a later line's 429 vocabulary was
    # attributed to the first ERROR line and a valid answer read as refused. Every Unicode mandatory line break splits.
    for sep in ("\u000b", "\u000c", "\u001c", "\u001d", "\u001e"):
        ans = "ERROR: file not found" + sep + "ERROR: HTTP 429"
        text = "ERROR: upstream probe returned 429; recovered"
        assert _classify(tmp_path, text, "codex", answer=ans) is None, repr(sep)
        # stderr sibling: the 429 sits on a line that is not ERROR-framed once the separator splits
        assert _classify(tmp_path, "ERROR: file not found" + sep + "HTTP 429", "codex", answer="") is None, repr(sep)
    # controls: LF still splits the same way, and a genuine ERROR-framed refusal line is still found after a VT
    assert _classify(tmp_path, "ERROR: file not found\nHTTP 429", "codex", answer="") is None
    r = _classify(tmp_path, "note\u000bERROR: HTTP 429", "codex", answer="")
    assert r is not None and r["kind"] == "provider-rate-limit", r


def test_r5_adv2_a1_ordinary_prose_that_starts_with_the_word_error_is_not_an_error_framed_line(tmp_path):
    # adversary r5 pass 2 A1: the ERROR frame matched case-INsensitively, so a real answer such as "Error handling for HTTP 429
    # is now implemented." was taken for an ERROR-framed refusal line and, with a recovered 429 on stderr, booked refused (125).
    recovered = "ERROR: upstream probe returned 429; recovered"
    for ans in ("Error handling for HTTP 429 is now implemented.", "error: rate limit handling added",
                "ERROR handling for HTTP 429 is now implemented.", "Errors: 429 responses are retried."):
        assert _classify(tmp_path, recovered, "codex", prompt="Summarize the completed fix in one sentence.", answer=ans) is None, ans
    # the same prose on stderr is narration, not a framed refusal line
    assert _classify(tmp_path, "Error handling for HTTP 429 is now implemented.\n", "codex", answer="") is None
    assert _classify(tmp_path, "error: rate limit reached\n", "codex", answer="") is None
    # controls: the real framing (upper case ERROR, a colon on an answer line) still classifies
    ans = "ERROR: You've hit your usage limit. Visit settings to purchase more credits or try again at Nov 9th, 2026 8:09 PM."
    r = _classify(tmp_path, ans + "\n", "codex", answer=ans)
    assert r is not None and r["kind"] == "provider-usage-limit", r
    r = _classify(tmp_path, REAL_CODEX_USAGE_LIMIT_STDERR, "codex", answer="")
    assert r is not None and r["kind"] == "provider-usage-limit", r


def test_r5_adv2_a2_a_present_but_null_or_empty_terminal_reason_is_not_absence(tmp_path):
    # adversary r5 pass 2 A2: "absent or completed" is the contract. A present terminal_reason of null or "" was collapsed to
    # '' by the text reader and then skipped by a truthiness guard, so it passed as absence. Present and not exactly
    # "completed" is refused; absent still passes.
    for tr in ('null', '""', '"   "', '[]', '{}', '0', 'false', '"Completed"', '"completed "'):
        env = '{"type":"result","subtype":"success","is_error":false,"terminal_reason":%s}\n' % tr
        r = _work_evidence(tmp_path, "claude", env, 0)
        assert r["workCompleted"] is False and str(r["reason"]).startswith("terminal-reason-"), (tr, r)
    ok_absent = '{"type":"result","subtype":"success","is_error":false,"result":"done"}\n'
    assert _work_evidence(tmp_path, "claude", ok_absent, 0)["workCompleted"] is True
    ok_done = '{"type":"result","subtype":"success","is_error":false,"terminal_reason":"completed"}\n'
    assert _work_evidence(tmp_path, "claude", ok_done, 0)["workCompleted"] is True


def test_r3c_a4_an_array_typed_result_line_is_not_the_envelope_and_hides_no_refusal(tmp_path):
    diag = '{"type":["result"],"subtype":"success","is_error":false}\n'
    r = _work_evidence(tmp_path, "claude", diag, 0)
    assert r["workCompleted"] is False, r
    both = diag + REAL_CLAUDE_429_ENVELOPE
    assert _classify(tmp_path, "", "claude", answer=both) is not None


def test_invoke_lane_writes_the_selected_answer_to_the_output_file_when_the_last_message_has_no_substance():
    # adversary A4 (2nd pass): outputSha256 hashes $final while outputPath is the last-message file.
    body = LANE_RUNNER.read_text(encoding="utf-8")
    needle = ("if (-not $timedOut -and (Test-LaneAnswerHasSubstance -Answer $codexAnswerEvidence) "
              "-and -not (Test-LaneAnswerHasSubstance -Answer $lastMessage)) {\n        Write-Utf8NoBom $lastPath $codexAnswerEvidence")
    assert needle.replace("\n", "\r\n") in body or needle in body, "selected answer must be written to the receipt output file"
    assert body.index(needle.split("\n")[0]) < body.index("outputSha256 = Get-Sha256 $final")


def test_invoke_lane_assigns_the_codex_answer_evidence_exactly_once():
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assigns = re.findall(r"\$codexAnswerEvidence\s*=\s*(.+)", body)
    assert sorted(a.strip() for a in assigns) == sorted(["''", "Get-CodexLaneAnswer -LastMessage $lastMessage -Stdout $stdout"]), assigns
    # both consumers read that one variable; the refusal call no longer reads stdout alone for codex
    assert "Get-ProviderRefusal -Text $stderrText -Answer $refusalAnswer -Engine $cfg.engine -Prompt $Prompt" in body
    assert "$refusalAnswer = if ($cfg.engine -eq 'codex') { $codexAnswerEvidence } else { $stdout }" in body
    assert "Get-ProviderRefusal -Text $stderrText -Answer $stdout" not in body


def test_invoke_lane_receipt_separates_process_ended_from_complete():
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "processEnded = $processEnded" in body
    assert "complete     = $workCompleted" in body
    assert "workEvidence = $workEvidence" in body
    assert "elseif ($workCompleted) { 'complete' }" in body, "state=complete must require work evidence"
    assert "elseif ($processEnded) { 'ended-incomplete' }" in body


def test_invoke_lane_propagates_a_refusal_as_125_ahead_of_the_child_code():
    # 124 timeout, 127 never-completed, 125 provider refused: three sentinels, three meanings.
    # The refusal clause must come FIRST and break, because PowerShell's switch runs every
    # matching clause and a refusal can arrive with any child exit code.
    body = LANE_RUNNER.read_text(encoding="utf-8")
    i_refused = body.index("{ $null -ne $providerRefusal } { 125; break }")
    i_timeout = body.index("-1      { 124 }")
    assert i_refused < i_timeout


# =============================================================================================
# ASTRA-LANE-1: close the name-keyed edit hole, make Claude-lane effort real, add a read-only
# Astra judgement lane.
# =============================================================================================


def test_invoke_lane_edit_refusal_is_keyed_on_engine_not_lane_name():
    """THE HOLE: the old guard was `$Lane -eq 'sol' -or $Lane -eq 'luna'`, an enumerated list of
    lane NAMES. A new codex row (astra) added to $LANES without also being added to that list
    would silently pass -AllowEdits through to codex exec with workspace-write and no Claude
    hook watching it. Keying on `$LANES[$Lane].engine -eq 'codex'` makes every future codex row
    refuse edits by construction, with nothing left to remember to update."""
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "$AllowEdits -and $LANES[$Lane].engine -eq 'codex'" in body, (
        "the edit-refusal guard must read the engine out of the lane table, not enumerate names"
    )
    assert "$Lane -eq 'sol' -or $Lane -eq 'luna'" not in body, (
        "the name-enumerated guard is exactly the hole this change closes"
    )


def test_invoke_lane_astra_edit_is_refused_before_any_rundir_is_created(tmp_path):
    cmd = (
        "try { & '%s' -Lane astra -Prompt 'x' -WorkDir '%s' -AllowEdits -AllowedTools 'Read' } "
        "catch { $_.Exception.Message }" % (LANE_RUNNER.as_posix(), tmp_path.as_posix())
    )
    result = run_pwsh_command(cmd)
    assert "codex-lane-never-edits" in (result.stdout + result.stderr), result.stdout + result.stderr
    assert not (tmp_path / ".claude-state" / "fleet-runs").exists(), (
        "a run dir was created before the edit refusal fired -- the refusal must precede any "
        "run-dir or receipt-slot creation"
    )


def test_invoke_lane_sol_edit_refusal_still_works_after_the_engine_rekey(tmp_path):
    # Regression: re-keying the guard from lane name to engine must not change sol/luna's own
    # outcome, only how it is decided.
    cmd = (
        "try { & '%s' -Lane sol -Prompt 'x' -WorkDir '%s' -AllowEdits -AllowedTools 'Read' } "
        "catch { $_.Exception.Message }" % (LANE_RUNNER.as_posix(), tmp_path.as_posix())
    )
    result = run_pwsh_command(cmd)
    assert "codex-lane-never-edits" in (result.stdout + result.stderr), result.stdout + result.stderr


def test_invoke_lane_sonnet_edit_is_not_refused_by_the_codex_only_guard(tmp_path):
    # Control: a claude-engine lane must still reach the (separate) allowlist-required guard,
    # never the codex-only refusal -- proves the rekey did not widen the refusal to every engine.
    cmd = (
        "try { & '%s' -Lane sonnet -Prompt 'x' -WorkDir '%s' -AllowEdits -AllowedTools 'ALL' } "
        "catch { $_.Exception.Message }" % (LANE_RUNNER.as_posix(), tmp_path.as_posix())
    )
    result = run_pwsh_command(cmd)
    blob = result.stdout + result.stderr
    assert "allowlist-required" in blob, blob
    assert "codex-lane-never-edits" not in blob, blob


def test_lane_provider_refusal_classifies_by_engine_not_lane_name():
    """Astra needs no new branch here: Get-ProviderRefusal / Get-RefusalKind take only
    -Engine (never a lane id), and Invoke-Lane.ps1 always calls it with -Engine $cfg.engine.
    A new codex-engine lane is classified identically to sol/luna with zero changes to this
    file -- confirmed rather than assumed, per the packet's own instruction to check which."""
    refusal_body = REFUSAL_HELPER.read_text(encoding="utf-8")
    assert "function Get-RefusalKind" in refusal_body
    assert "$Lane" not in refusal_body, (
        "lane-provider-refusal.ps1 must stay engine-keyed; a lane-name branch here would need "
        "a matching astra arm and silently miss the next new lane too"
    )
    lane_body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "Get-ProviderRefusal -Text $stderrText -Answer $refusalAnswer -Engine $cfg.engine -Prompt $Prompt" in lane_body


def test_claude_lane_child_effort_applies_the_resolved_table_effort_not_only_an_override():
    """THE BUG: only an explicit -ReasoningEffort ever reached CLAUDE_CODE_EFFORT_LEVEL, so a
    lane dispatched with no override (the common case) ran at whatever the claude CLI's own
    default effort is -- while the receipt recorded $cfg.effort (the table value) as if it had
    been applied. $cfg.effort already IS the effective value by this point (the table default,
    overridden by -ReasoningEffort when supplied at line ~281), so gating the environment
    variable on $cfg.effort instead of the raw override makes what runs match what is recorded,
    and an explicit override still wins because it already mutated $cfg.effort upstream."""
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "if ($cfg.engine -eq 'claude' -and $cfg.effort) {" in body, (
        "the environment-variable gate must key on the resolved $cfg.effort, not the raw override"
    )
    assert "$psi.Environment['CLAUDE_CODE_EFFORT_LEVEL'] = $cfg.effort" in body
    assert "$psi.Environment['CLAUDE_CODE_EFFORT_LEVEL'] = $ReasoningEffort" not in body, (
        "the old gate ignored every table-default effort for a lane with no explicit override"
    )
    # the override must still take effect, and must do so BEFORE the environment variable is set
    i_override = body.index("if ($ReasoningEffort) { $cfg.effort = $ReasoningEffort }")
    i_applied = body.index("if ($cfg.engine -eq 'claude' -and $cfg.effort) {")
    assert i_override < i_applied, "an explicit -ReasoningEffort must resolve into $cfg.effort before it is applied"


def test_receipt_effort_field_already_records_the_same_resolved_value_that_is_applied():
    # The receipt's `effort` field reads $cfg.effort -- the same variable now gating the
    # environment variable above -- so a claude lane's receipt can never again claim an effort
    # that was not actually requested of the child process.
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "effort       = $cfg.effort" in body


def test_fable_lane_resolves_to_high_effort_by_default():
    # Binding fleet owner ruling, 2026-09-08: Fable spends tokens only on important complex
    # reviews and runs at high effort by default (agents/orchestration-tiering.md).
    # LANE-MODEL-CURRENCY-1 (2026-09-26): the pinned id `claude-fable-5` is replaced by the
    # floating CLI alias `fable`, so the row can never go stale the way a pinned id would.
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "fable  = @{ engine = 'claude'; model = 'fable';  effort = 'high';" in body


def test_astra_lane_row_is_a_read_only_high_effort_codex_judgement_lane():
    # LANE-MODEL-CURRENCY-1 (owner ruling 2026-09-26): astra's earlier 'xhigh' effort and
    # pinned `gpt-6-astra` id are both superseded -- every lane, astra included, now runs at
    # 'high' effort (never max/xhigh), and a codex row names a TIER ('astra'), resolved to the
    # current highest-version slug at launch by Resolve-CodexModelTier, never a pinned slug.
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "astra  = @{ engine = 'codex';  tier = 'astra';   effort = 'high'; role = 'tie-breaker-design-arbiter' }" in body
    assert "ValidateSet('opus', 'sonnet', 'fable', 'sol', 'luna', 'astra', 'terra')" in body


def test_lanes_table_pins_no_model_id_and_every_effort_is_high():
    # LANE-MODEL-CURRENCY-1: the defect class this card closes is a version written down
    # somewhere going stale. Every claude row's `model` must be a bare CLI alias (never a
    # `claude-*` id), every codex row must name a `tier` (never a `gpt-*` id), and every row's
    # effort must be exactly 'high' -- never max/xhigh, per the owner's ruling.
    body = LANE_RUNNER.read_text(encoding="utf-8")
    lanes_block = body[body.index("$LANES = @{"):body.index("# Absolute launcher paths")]
    lane_lines = [ln for ln in lanes_block.splitlines() if "engine = " in ln]
    assert len(lane_lines) == 7, "expected seven lane rows (opus, sonnet, fable, sol, luna, astra, terra)"
    for line in lane_lines:
        assert not re.search(r"model = 'claude-[a-z0-9.-]+'", line), (
            "a claude-engine row pins a versioned model id instead of a floating alias: %s" % line
        )
        assert not re.search(r"'gpt-[0-9]", line), (
            "a codex-engine row pins a versioned model slug instead of a tier: %s" % line
        )
        assert "effort = 'high'" in line, "every lane row must resolve to 'high' effort: %s" % line
        if "engine = 'claude'" in line:
            assert "model = '" in line and "tier = " not in line
        else:
            assert "tier = '" in line and "model = " not in line


def test_terra_lane_row_is_a_read_only_high_effort_codex_visual_judge():
    # VISUAL-JUDGE-TERRA-LANE-1: terra names a TIER (resolved at launch to the highest listed
    # gpt-<ver>-terra slug, today gpt-6.1-terra), never a pinned slug; high effort; and, being a
    # codex-engine row, read-only by construction (codex-lane-never-edits).
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "terra  = @{ engine = 'codex';  tier = 'terra';   effort = 'high'; role = 'visual-judge' }" in body


def test_invoke_lane_terra_edit_is_refused_before_any_rundir_is_created(tmp_path):
    cmd = (
        "try { & '%s' -Lane terra -Prompt 'x' -WorkDir '%s' -AllowEdits -AllowedTools 'Read' } "
        "catch { $_.Exception.Message }" % (LANE_RUNNER.as_posix(), tmp_path.as_posix())
    )
    result = run_pwsh_command(cmd)
    assert "codex-lane-never-edits" in (result.stdout + result.stderr), result.stdout + result.stderr
    assert not (tmp_path / ".claude-state" / "fleet-runs").exists()


def test_image_paths_is_keyed_on_engine_and_attached_with_the_codex_image_flag():
    # VISUAL-JUDGE-TERRA-LANE-1: `codex exec -i, --image <FILE>...` (pinned codex 0.160.1 help). The
    # guard reads the engine from the lane table (never a lane name), and the codex argv puts the
    # variadic -i pairs ahead of -m so a flag token ends the list before the '-' stdin marker.
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "[string[]]$ImagePaths = @()," in body
    assert "if ($LANES[$Lane].engine -ne 'codex') {" in body
    assert "image-paths-codex-only" in body and "image-path-missing" in body and "image-path-bad-extension" in body
    assert "$imageExt -ne '.png' -and $imageExt -ne '.jpg'" in body
    # adversary A1-A3: native ProviderPath on the FileSystem provider only, no comma, and a hashed run-dir snapshot is attached.
    assert "$imageFull = $imageResolved.ProviderPath" in body and "$imageResolved.Provider.Name -ne 'FileSystem'" in body
    assert "image-path-bad-character" in body and "$imageFull.Contains(',')" in body
    assert "[System.IO.File]::Exists($snapshot)" in body
    copy_call = "Copy-ImageSnapshot -Source $attachment.source -Dest $snapshot -Clock $sw -LimitMs ($TimeoutSec * 1000.0)"
    assert copy_call in body
    assert body.index(copy_call) < body.index("$imageArgs += @('-i', $attachment.path)")
    # r2 adversary A1-A3: empty entries are refused (not filtered away), the snapshot is hashed while it is copied under the
    # lane deadline, and no -Force-less Get-Item/Get-FileHash metadata read of the (possibly Hidden) snapshot remains.
    assert "image-path-empty" in body and "Where-Object { -not [string]::IsNullOrWhiteSpace($_) })" not in body.split("$ImagePathsGiven =")[1].split("\n")[0]
    assert "image-copy-timeout" in body and "$Clock.Elapsed.TotalMilliseconds -ge $LimitMs" in body
    # pass-2b A1-A3: only a file this call created is deleted, reads are cancellable at the deadline, and the deadline is a TimeoutException.
    # r4 B1: no delete BY PATH after the handle is gone (the partial is removed by closing its delete-on-close handle); the collision refusal carries the image-path- prefix.
    copy_body = body[body.index("# BEGIN Copy-ImageSnapshot"):body.index("# END Copy-ImageSnapshot")]
    assert "[System.IO.FileOptions]::DeleteOnClose" in copy_body and "[MlvImageSnap]::KeepOnClose" in copy_body
    assert "[System.IO.File]::Delete(" not in copy_body and "image-path-snapshot-collision" in body and "image-snapshot-collision" not in body
    # r4 B2: the snapshot is held FileShare.Read until the child exits, then re-hashed; a mismatch is the typed image-snapshot-mutated failure.
    # r5: the hold is opened Asynchronous so its digest reads are cancellable at the lane deadline (H1).
    assert "[System.IO.FileShare]::Read, 4096, [System.IO.FileOptions]::Asynchronous)" in copy_body and "image-snapshot-mutated" in body
    assert body.index("Get-ImageHoldDigest -Hold $ImageHolds[$hi]") > body.index("$exitCode = if ($timedOut) { -1 } else { $proc.ExitCode }")
    # r5 B1: codex is handed the RESOLVED path of the held object (GetFinalPathNameByHandle), with the reparse-ancestor refusal; r5 B2: a
    # digest I/O failure is typed (image-path-snapshot-unreadable before launch, image-snapshot-unverifiable after it), never a false mutation.
    assert "[MlvImageSnap]::FinalPath($hold.SafeFileHandle)" in copy_body and "image-path-reparse-ancestor" in copy_body
    assert "$snapshot = [string]$snapshotInfo.Path" in body
    assert "image-path-snapshot-unreadable" in copy_body and "image-snapshot-unverifiable" in body and "image-snapshot-path-changed" in body
    assert "image-digest-timeout" in copy_body
    assert "$in.ReadAsync($buf, 0, $buf.Length, $cts.Token)" in body and "[System.IO.FileOptions]::Asynchronous" in body
    assert 'throw [System.TimeoutException]::new("image-copy-timeout' in body
    assert "(Get-Item -LiteralPath $snapshot)" not in body and "Get-FileHash -LiteralPath $snapshot" not in body
    assert "foreach ($attachment in $ImageAttachments) { $imageArgs += @('-i', $attachment.path) }" in body
    i_images = body.index("$argv = @('exec') + $imageArgs + @(")
    i_model = body.index("'-m', $codexLaunchModel,")
    assert i_images < i_model
    assert "$receipt['imagePaths'] = @($ImageAttachments)" in body
    argv_block = body[i_images:body.index("# ---------------------------------------------------------------- run, bounded")]
    assert "terra" not in argv_block and "$Lane -eq" not in argv_block, (
        "the codex argv build must stay lane-name-agnostic"
    )


def test_invoke_lane_claude_lane_with_image_paths_is_refused_with_a_typed_error(tmp_path):
    png = tmp_path / "strip.png"
    png.write_bytes(b"\x89PNG")
    cmd = (
        "try { & '%s' -Lane sonnet -Prompt 'x' -WorkDir '%s' -ImagePaths '%s' } "
        "catch { $_.Exception.Message }" % (LANE_RUNNER.as_posix(), tmp_path.as_posix(), png.as_posix())
    )
    result = run_pwsh_command(cmd)
    assert "image-paths-codex-only" in (result.stdout + result.stderr), result.stdout + result.stderr
    assert not (tmp_path / ".claude-state" / "fleet-runs").exists()


def test_astra_reuses_the_engine_generic_codex_argv_branch_verbatim():
    """No lane-specific branch exists or is needed: the codex argv-build block keys off
    $cfg.engine/$cfg.model/$cfg.effort/$sandbox, all resolved from the SAME table row lookup
    every other codex lane goes through -- so astra gets `-s read-only` (the $AllowEdits-false
    default, since astra is never granted edits) and `-c model_reasoning_effort="high"` by
    construction, the same way sol/luna already do, without a new conditional to test."""
    body = LANE_RUNNER.read_text(encoding="utf-8")
    start = body.index("} else {\n    $exe  = $CODEX_EXE")
    end = body.index("# ---------------------------------------------------------------- run, bounded")
    codex_branch = body[start:end]
    assert "$sandbox = if ($AllowEdits) { 'workspace-write' } else { 'read-only' }" in codex_branch
    assert "'-s', $sandbox" in codex_branch
    assert 'model_reasoning_effort=`"{0}`"' in codex_branch and "-f $cfg.effort" in codex_branch
    assert "$Lane -eq" not in codex_branch, (
        "the codex argv build must stay lane-name-agnostic; a per-name branch here is exactly "
        "the pattern that left the edit-refusal guard stale"
    )


def test_xhigh_effort_is_never_assigned_to_a_claude_engine_table_row():
    body = LANE_RUNNER.read_text(encoding="utf-8")
    lanes_block = body[body.index("$LANES = @{"):body.index("# Absolute launcher paths")]
    for line in lanes_block.splitlines():
        if "engine = 'claude'" in line:
            assert "xhigh" not in line, "a claude-engine lane row claims an xhigh effort: %s" % line
    # The table is the only place a lane's effort is authored (line ~119's own comment); the sole
    # runtime path that can still change it is -ReasoningEffort, whose ValidateSet excludes
    # 'xhigh' entirely, so neither a caller override nor a codex-only table value can put 'xhigh'
    # onto a claude lane's child process.
    assert "[ValidateSet('', 'low', 'medium', 'high')]" in body, (
        "the -ReasoningEffort override must not admit 'xhigh' -- that is the only runtime path "
        "that could otherwise push an engine-illegal effort onto a claude lane"
    )


def test_a_real_lane_launch_refuses_any_effort_other_than_high():
    """LANE-MODEL-CURRENCY-1 round 2 (sol blocker 1, owner ruling 2026-09-26): -ReasoningEffort's
    ValidateSet above still syntactically admits 'low'/'medium' (existing containment fixture
    tests rely on that to prove the override mechanically reaches the child), but a REAL launch
    -- $CLAUDE_EXE/$CODEX_EXE unmodified from their own $REAL_CLAUDE_EXE/$REAL_CODEX_EXE twins --
    must now refuse before ever starting a provider process. This pins the refusal's source
    shape; tests/coordination/test_lane_containment.py::test_real_lane_launch_refuses_non_high_effort
    proves it end-to-end against a fixture-forced 'real' launch."""
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "$REAL_CLAUDE_EXE = Join-Path $env:APPDATA 'npm\\claude.cmd'" in body
    assert "$REAL_CODEX_EXE  = Join-Path $env:APPDATA 'npm\\codex.cmd'" in body
    assert "$ConfiguredExeForLane -eq $RealExeForLane -and $cfg.effort -ne 'high'" in body, (
        "the refusal must be scoped to a launch whose exe was never replaced away from the real one"
    )
    assert 'lane-effort-must-be-high' in body
    # The actual throw is deferred into the main try (so a refusal still yields a normal
    # 'failed' receipt and non-zero exit), and must fire before the dispatch ledger row and
    # before any argv/process-start code for either engine.
    i_refusal_computed = body.index("$LaneEffortMustBeHighRefusal = ")
    i_throw = body.index("if ($LaneEffortMustBeHighRefusal) { throw $LaneEffortMustBeHighRefusal }")
    i_ledger = body.index("DISPATCH LEDGER ROW")
    i_claude_argv = body.index("if ($cfg.engine -eq 'claude') {\n    $exe  = $CLAUDE_EXE")
    assert i_refusal_computed < i_throw < i_ledger < i_claude_argv


def test_codex_selected_model_is_recorded_before_resolved_model_is_ever_proven():
    """LANE-MODEL-CURRENCY-1 round 2 (sol blocker 2): the pre-launch model choice is recorded
    as selectedModel, never resolvedModel, until the child is proven to have run. Pins that
    $ResolvedModel is no longer assigned in the codex tier-resolution block (the exact defect
    sol's repro exercised: Process.Start throwing after the old code had already set
    resolvedModel), and that the receipt exposes selectedModel as its own field."""
    body = LANE_RUNNER.read_text(encoding="utf-8")
    assert "$SelectedModel = $codexLaunchModel" in body
    assert "$SelectedModel = $claudeLaunchModel" in body
    assert "$ResolvedModel = $codexLaunchModel" not in body, (
        "resolvedModel must never be assigned from the pre-launch choice before Process.Start"
    )
    assert "selectedModel    = $SelectedModel" in body
    # resolvedModel is filled in for codex only after exit, gated on a clean, non-timed-out,
    # non-empty-output completion -- the minimum evidence bar the card sets.
    i_codex_resolved = body.index("if (-not $timedOut -and $exitCode -eq 0 -and -not [string]::IsNullOrWhiteSpace($final)) {\n        $ResolvedModel = $SelectedModel\n    }")
    i_wait_for_exit = body.index("$exitCode = if ($timedOut) { -1 } else { $proc.ExitCode }")
    assert i_wait_for_exit < i_codex_resolved, (
        "the exit code must be known (the child proven to have run) before resolvedModel can be filled in"
    )


def test_resolve_codex_model_tier_ok_check_uses_the_strictmode_safe_indexer():
    """CODEX-RESOLVER-UNTYPED-EDGE-1 (fable hardening): the ok-check and error extraction must
    use the `.PSObject.Properties[name]` indexer -- the same idiom this file's own modelUsage
    comment (see test above referencing 'PSObject.Properties[' usage) documents as safe
    unconditionally -- never bare `.ok` dot access or `.PSObject.Properties.Name -contains`,
    both of which throw under this file's `Set-StrictMode -Version Latest` on a resolver result
    that is valid JSON but lacks the expected shape (e.g. '{}' or JSON without 'ok')."""
    body = LANE_RUNNER.read_text(encoding="utf-8")
    fn_start = body.index("function Resolve-CodexModelTier")
    fn_end = body.index("\n}\n", fn_start)
    fn_body = body[fn_start:fn_end]
    assert "$resolverParsed.PSObject.Properties['ok']" in fn_body
    assert "$resolverParsed.PSObject.Properties['error']" in fn_body
    assert "-not $resolverParsed.ok" not in fn_body, (
        "bare dot access on a possibly-absent 'ok' property throws under Set-StrictMode Latest"
    )
    assert "$resolverParsed.PSObject.Properties.Name -contains" not in fn_body, (
        "enumerating .Name over a zero-property PSMemberInfoCollection throws under Set-StrictMode Latest"
    )


def test_astra_is_absent_from_the_timer_reachable_lane_lists():
    """Structural 'the top tier never runs a heartbeat': Invoke-Workstream.ps1 and
    Invoke-WorkstreamLoop.ps1 own SEPARATE -Lane ValidateSets and are explicitly out of scope
    for this change. Leaving them untouched is what keeps astra unreachable from anything on a
    schedule; this test pins that as a fact rather than an assumption."""
    workstream_body = WORKSTREAM.read_text(encoding="utf-8")
    loop_body = LOOP.read_text(encoding="utf-8")
    assert "ValidateSet('opus','sonnet','fable','sol','luna')" in workstream_body
    assert "ValidateSet('', 'opus', 'sonnet', 'fable', 'sol', 'luna')" in loop_body
    assert "astra" not in workstream_body
    assert "astra" not in loop_body
    # VISUAL-JUDGE-TERRA-LANE-1: terra is likewise reachable only by an explicit Invoke-Lane call.
    assert "terra" not in workstream_body
    assert "terra" not in loop_body


# =============================================================================================
# TOOL-LOOP-PLUMBING-1: install-arg forwarding, kind-based lane resolution, the editing dispatch
# (worktree + composer + reservations + kill-switch recheck), and the pre-dispatch PR-review
# evidence exporter.
# =============================================================================================

LOOP_INSTALL_ARGS = ROOT / "tools" / "coordination" / "loop-install-args.ps1"
COMPOSE_CLI = ROOT / "tools" / "coordination" / "Compose-LanePrompt.ps1"
EXPORT_PR_EVIDENCE = ROOT / "tools" / "coordination" / "Export-PrReviewEvidence.ps1"
TEMPLATE_TEXT = (ROOT / "docs" / "lane-prompts" / "v2" / "product-card-TEMPLATE.md").read_text(encoding="utf-8")


def run_pwsh_command(cmd):
    return subprocess.run(
        ["pwsh", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", cmd],
        text=True, capture_output=True,
    )


# --- loop-install-args.ps1: -Install must persist EVERY schedulable parameter --------------
# UNTIL THIS CARD -Install persisted only four of the loop's own parameters (DailyBudget,
# MaxDispatchesPerCycle, TimeoutSec, StaleHours) and silently dropped -Tracks/-Lane/-AllowEdits,
# so a reinstall reset every one of them to its default -- the same class of defect that made the
# 2026-09-03 budget-flag omission an emergency. Get-InstallArgLine/Resolve-Tracks are pure and
# dot-sourced precisely so they can be tested without running the loop itself.

def call_get_install_arg_line(tracks, lane="", allow_edits=False):
    tracks_literal = "@(" + ",".join("'%s'" % t for t in tracks) + ")"
    cmd = (
        ". '%s'; Get-InstallArgLine -ScriptPath 'X:\\loop.ps1' -DailyBudget 12 "
        "-MaxDispatchesPerCycle 2 -TimeoutSec 1500 -StaleHours 12 -Tracks %s%s%s"
        % (
            LOOP_INSTALL_ARGS.as_posix(),
            tracks_literal,
            " -Lane %s" % lane if lane else "",
            " -AllowEdits" if allow_edits else "",
        )
    )
    return run_pwsh_command(cmd)


def test_install_arg_line_forwards_tracks_lane_and_allowedits():
    result = call_get_install_arg_line(["product", "playback"], lane="sonnet", allow_edits=True)
    assert result.returncode == 0, result.stderr
    line = result.stdout.strip()
    assert '-Tracks "product,playback"' in line, line
    assert "-Lane sonnet" in line, line
    assert "-AllowEdits" in line, line


def test_install_arg_line_omits_lane_and_allowedits_when_unset():
    result = call_get_install_arg_line(["playback"])
    assert result.returncode == 0, result.stderr
    line = result.stdout.strip()
    assert '-Tracks "playback"' in line, line
    assert "-Lane" not in line, line
    assert "-AllowEdits" not in line, line


def test_resolve_tracks_splits_a_comma_joined_single_string():
    """A pwsh -File scheduled-task action hands -Tracks back as ONE literal string; Resolve-Tracks
    is what the loop calls immediately after binding $Tracks to undo that."""
    cmd = ". '%s'; (Resolve-Tracks -Tracks @('product,playback')) -join '|'" % LOOP_INSTALL_ARGS.as_posix()
    result = run_pwsh_command(cmd)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "product|playback"


def test_resolve_tracks_leaves_a_genuine_multi_element_array_alone():
    cmd = ". '%s'; (Resolve-Tracks -Tracks @('product','playback')) -join '|'" % LOOP_INSTALL_ARGS.as_posix()
    result = run_pwsh_command(cmd)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "product|playback"


def test_resolve_tracks_does_not_split_a_single_track_that_has_no_comma():
    cmd = ". '%s'; (Resolve-Tracks -Tracks @('UNSET')) -join '|'" % LOOP_INSTALL_ARGS.as_posix()
    result = run_pwsh_command(cmd)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "UNSET"


def test_a_dry_run_cycle_started_from_the_persisted_arg_line_reports_the_resolved_tracks():
    """Proves the round trip through REAL pwsh -File argument binding, not just the pure
    Resolve-Tracks function in isolation: -Tracks "product,playback" arrives at the loop as a
    single-element array and must still resolve and print as two comma-separated tracks.
    -MaxDispatchesPerCycle 0 means no dispatch is attempted regardless of the real board's queue
    state, and the kill switch (armed or not) is checked only AFTER this line is printed.

    MINOR 4 (sol round-1 review): this used to hand-reconstruct the scheduled-task argument list
    directly as a Python literal (-Tracks "product,playback" -Lane sonnet -AllowEdits), never
    actually calling Get-InstallArgLine -- so a regression in the arg-line BUILDER itself (a
    dropped flag, wrong quoting, wrong flag spelling) would not show up here even though this
    test's whole point is the exact-line install/reinstall contract. Now it calls
    Get-InstallArgLine for real, takes its ACTUAL returned string, and parses THAT string into an
    argv list -- exactly what a `pwsh -File` scheduled-task action does with a persisted
    Arguments string -- before starting the -DryRun cycle from it."""
    # -MaxDispatchesPerCycle 0 goes INTO the persisted line itself (not appended afterwards): the
    # loop's own param binder throws "specified more than once" if the same flag appears twice in
    # argv, and 0 makes the per-track dispatch loop break before attempting a single real
    # dispatch against the live board, which -DryRun alone would not prevent (it would still
    # forward -DryRun to up to MaxDispatchesPerCycle real dispatcher invocations).
    get_line_cmd = (
        ". '%s'; Get-InstallArgLine -ScriptPath '%s' -DailyBudget 12 -MaxDispatchesPerCycle 0 "
        "-TimeoutSec 1500 -StaleHours 12 -Tracks @('product','playback') -Lane sonnet -AllowEdits"
        % (LOOP_INSTALL_ARGS.as_posix(), LOOP.as_posix())
    )
    line_result = run_pwsh_command(get_line_cmd)
    assert line_result.returncode == 0, line_result.stdout + line_result.stderr
    arg_line = line_result.stdout.strip()
    assert '-Tracks "product,playback"' in arg_line, arg_line
    assert '-Lane sonnet' in arg_line, arg_line
    assert '-AllowEdits' in arg_line, arg_line

    # shlex with posix=False keeps Windows-style backslash paths intact (no backslash-escape
    # processing) while still respecting quotes for word-splitting; the quote characters
    # themselves are left attached and must be stripped before use as a real argv element,
    # since subprocess.run's list form passes each element through literally (no shell requoting).
    raw_tokens = shlex.split(arg_line, posix=False)
    argv = [t[1:-1] if len(t) >= 2 and t[0] == '"' and t[-1] == '"' else t for t in raw_tokens]

    result = subprocess.run(
        ["pwsh.exe", *argv, "-DryRun"],
        text=True, capture_output=True, timeout=120,
    )
    assert "LOOP: tracks=product, playback" in result.stdout, (
        "argLine=%r argv=%r\n%s%s" % (arg_line, argv, result.stdout, result.stderr)
    )


# --- kind/owner/scope-based lane resolution (deliverable 2) ---------------------------------

def test_kind_and_owner_resolve_the_lane_to_sonnet():
    """0.18 seeds every product/playback card with kind and owner=sonnet; the dispatcher must
    route it to the sonnet lane with no explicit -Lane, replacing the old needsShell-only
    heuristic for any card that names both fields."""
    with_tmp_result = run_dispatcher_lane_test(
        {"id": "TEST-KIND-1", "state": "queued", "track": "product", "kind": "product",
         "owner": "sonnet", "priority": 1},
        "-Track", "product",
    )
    assert "lane=sonnet" in with_tmp_result.stdout, with_tmp_result.stdout + with_tmp_result.stderr


def test_a_kind_only_card_is_not_selected_by_track_filtering():
    """S82: track SELECTION stays keyed on the queue's own `track` field, never on `kind` -- a
    card that carries kind=product but no track field is UNSET on track (Get-Track only reads
    `track`) and must not be picked by an explicit -Track product, even though its kind matches.
    An explicit non-auto -Track that matches nothing reports NO-LIVE-CARDS on that track (a
    distinct, pre-existing diagnostic from the auto-pool's own no-board-track-set) -- what this
    test actually pins is that the card is never selected, whichever diagnostic explains why."""
    result = run_dispatcher_lane_test(
        {"id": "TEST-KIND-ONLY-1", "state": "queued", "kind": "product", "owner": "sonnet", "priority": 1},
        "-Track", "product",
    )
    assert "WORKSTREAM: track=product card=TEST-KIND-ONLY-1" not in result.stdout, result.stdout + result.stderr
    assert result.returncode != 0


def test_a_recon_scope_prefix_routes_to_luna():
    result = run_dispatcher_lane_test(
        {"id": "TEST-RECON-1", "state": "queued", "track": "factory", "priority": 1,
         "scope": "RECON: survey the CI queue"},
        "-Track", "factory",
    )
    assert "lane=luna" in result.stdout, result.stdout + result.stderr


def test_a_review_scope_prefix_routes_to_fable():
    result = run_dispatcher_lane_test(
        {"id": "TEST-REVIEW-1", "state": "queued", "track": "factory", "priority": 1,
         "scope": "REVIEW: read the plan"},
        "-Track", "factory",
    )
    assert "lane=fable" in result.stdout, result.stdout + result.stderr


def test_explicit_lane_wins_over_kind_based_resolution():
    result = run_dispatcher_lane_test(
        {"id": "TEST-EXPLICIT-1", "state": "queued", "track": "product", "kind": "product",
         "owner": "sonnet", "priority": 1},
        "-Track", "product", "-Lane", "fable",
    )
    assert "lane=fable" in result.stdout, result.stdout + result.stderr


def run_dispatcher_lane_test(item, *extra):
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        return run_dispatcher(Path(td), [item], *extra)


# --- deliverable 9 wiring: the dispatcher itself must call the pre-dispatch PR-review evidence
# exporter before a review-lane starts (MAJOR 1, sol round-1 review). The exporter script has its
# own standalone tests further down; these three exercise the DISPATCHER's wiring specifically,
# with a fake exporter shim standing in for the real one -- matching the existing fake-gh shim
# pattern rather than re-testing the exporter in isolation, which is exactly what sol's finding
# says the previous suite was missing (the only reference to the exporter outside its own test
# was in this file, never in a production caller).

FAKE_EXPORTER_SHIM = (
    "param([int]$PrNumber,[string]$RunDir,[string]$RepoRoot,[string]$GhExe)\n"
    "if (-not (Test-Path -LiteralPath $RunDir)) { New-Item -ItemType Directory -Path $RunDir -Force | Out-Null }\n"
    "Set-Content -LiteralPath (Join-Path $RunDir 'exporter-called.txt') "
    "-Value ($PrNumber.ToString() + '|' + $RunDir)\n"
    "exit 0\n"
)

FAKE_EXPORTER_SHIM_REFUSES = (
    "param([int]$PrNumber,[string]$RunDir,[string]$RepoRoot,[string]$GhExe)\n"
    "Write-Output \"REFUSED: pr-head-drift before=a after=b pr=$PrNumber\"\n"
    "exit 3\n"
)


def test_a_review_lane_dispatch_calls_the_pr_evidence_exporter_before_the_lane_starts(tmp_path):
    """The dispatcher must call Export-PrReviewEvidence.ps1 itself before a review-lane (routed
    here by the REVIEW: scope rule to fable) starts, rather than leaving the lane to call `gh`
    and hit the read-only sandbox's Access-is-denied wall. Run under -DryRun (via
    run_dispatcher_lane_test), so the exporter call must happen BEFORE the dry-run exit -- exactly
    like the generic hosted-evidence export it sits beside."""
    fake_exporter = tmp_path / "fake-exporter.ps1"
    fake_exporter.write_text(FAKE_EXPORTER_SHIM, encoding="ascii")
    result = run_dispatcher_lane_test(
        {"id": "TEST-REVIEW-EVIDENCE-1", "state": "queued", "track": "factory", "priority": 1,
         "scope": "REVIEW: read the plan", "prNumber": 81},
        "-Track", "factory", "-ExporterPath", str(fake_exporter),
    )
    assert "lane=fable" in result.stdout, result.stdout + result.stderr
    # NOT \S+: the real board root is "C:\!Layi Wkspc\MLV-App", which contains a space, and
    # runDir is the last field on its line -- capture to end-of-line, not to the first whitespace.
    export_line = next(
        (l for l in result.stdout.splitlines() if "pre-dispatch review-evidence export" in l), None
    )
    assert export_line, "no export line reported: %s" % result.stdout
    run_dir = Path(export_line.split("runDir=", 1)[1].strip())
    marker = run_dir / "exporter-called.txt"
    try:
        assert marker.exists(), "the dispatcher never invoked the exporter: %s" % result.stdout
        assert marker.read_text(encoding="utf-8").startswith("81|"), marker.read_text(encoding="utf-8")
    finally:
        shutil.rmtree(run_dir, ignore_errors=True)


def test_a_review_lane_dispatch_is_refused_when_the_exporter_refuses(tmp_path):
    """Fail CLOSED, the opposite polarity of the generic hosted-evidence export: unverified PR
    evidence is worse than no review at all, so an exporter refusal must stop the dispatch."""
    fake_exporter = tmp_path / "fake-exporter-fail.ps1"
    fake_exporter.write_text(FAKE_EXPORTER_SHIM_REFUSES, encoding="ascii")
    result = run_dispatcher_lane_test(
        {"id": "TEST-REVIEW-EVIDENCE-2", "state": "queued", "track": "factory", "priority": 1,
         "scope": "REVIEW: read the plan", "prNumber": 81},
        "-Track", "factory", "-ExporterPath", str(fake_exporter),
    )
    assert "REFUSED review-evidence-export-failed" in result.stdout, result.stdout + result.stderr
    assert result.returncode != 0
    assert "WORKSTREAM: track=factory card=TEST-REVIEW-EVIDENCE-2" not in result.stdout


def test_a_review_lane_dispatch_with_no_pr_number_does_not_call_the_exporter(tmp_path):
    """Scoped to cards that actually name a PR: a review-lane card with nothing to bind the
    exporter's mandatory -PrNumber to must not attempt the call at all."""
    fake_exporter = tmp_path / "fake-exporter-unused.ps1"
    fake_exporter.write_text(FAKE_EXPORTER_SHIM, encoding="ascii")
    result = run_dispatcher_lane_test(
        {"id": "TEST-REVIEW-EVIDENCE-3", "state": "queued", "track": "factory", "priority": 1,
         "scope": "REVIEW: read the plan"},
        "-Track", "factory", "-ExporterPath", str(fake_exporter),
    )
    assert "lane=fable" in result.stdout, result.stdout + result.stderr
    assert "pre-dispatch review-evidence export" not in result.stdout, result.stdout


# --- editing dispatch: procedure/worktree/composition/reservations (deliverables 2,3,5,6,7) -

def sha256_of(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def write_fields_text(card_id, extra_lines=""):
    return (
        "# FIELDS for %s\n"
        "CARD_ID: %s\n"
        "PRIORITY: 1\n"
        "CLIP_OR_NONE: none\n"
        "ALLOWED_PATHS: some/path.cpp\n"
        "DELIVERABLE: do the thing\n"
        "ACCEPTANCE: run the test\n"
        "VERIFY_FIRST: check first\n"
        "%s" % (card_id, card_id, extra_lines)
    )


def write_fields_card(dir_path, card_id, extra_lines=""):
    path = Path(dir_path) / ("fields-%s.md" % card_id)
    path.write_text(write_fields_text(card_id, extra_lines), encoding="ascii")
    return path


def editing_board(tmp_path, with_lane_shim=True):
    root, head = fixture_template(("editing_board", with_lane_shim), lambda r: _build_editing_board(r, with_lane_shim)[1])
    shutil.copytree(root, tmp_path, dirs_exist_ok=True)
    return tmp_path / ".claude-state" / "coordination" / "dual-lane", head


def _build_editing_board(tmp_path, with_lane_shim=True):
    """A throwaway git repo playing the board root: a 'fork/master' ref for baseSha resolution
    and worktree-add, and the dual-lane coordination tree an editing dispatch reads from (the
    composer template, and by default a fake Start-EditingLane.ps1 shim so no real lane is ever
    started by a test)."""
    init_repo(tmp_path)
    subprocess.run(["git", "config", "user.email", "t@e.com"], cwd=tmp_path, check=True)
    subprocess.run(["git", "config", "user.name", "T"], cwd=tmp_path, check=True)
    (tmp_path / "seed.txt").write_text("seed\n")
    subprocess.run(["git", "add", "seed.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "seed"], cwd=tmp_path, check=True)
    head = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "update-ref", "refs/remotes/fork/master", head], cwd=tmp_path, check=True)

    dual = tmp_path / ".claude-state" / "coordination" / "dual-lane"
    (dual / "prompts" / "v2").mkdir(parents=True)
    (dual / "prompts" / "v2" / "product-card-TEMPLATE.md").write_text(TEMPLATE_TEXT, encoding="utf-8")
    (dual / "receipts").mkdir(parents=True, exist_ok=True)

    if with_lane_shim:
        shim = dual / "Start-EditingLane.ps1"
        shim.write_text(
            "param([string]$Lane,[string]$PromptFile,[string]$WorkDir,[string]$Card,"
            "[string]$RunDir,[string]$ExtraReadDir,[int]$TimeoutSec)\n"
            "Write-Output ('SHIM: lane=' + $Lane + ' card=' + $Card + ' workDir=' + $WorkDir)\n"
            "exit 0\n",
            encoding="ascii",
        )
    return dual, head


def editing_dispatch_env(tmp_path):
    e = dict(os.environ)
    e["MLV_BOARD_ROOT"] = str(tmp_path)
    return e


def cleanup_lane_worktree(board_root, card_id):
    """Best-effort cleanup: a real -DryRun (or shimmed real) editing dispatch creates then
    removes its own C:\\mlvtmp\\lane-<card>-<ts> worktree, but a failed assertion must not leak
    one if a bug ever leaves it behind."""
    for p in glob.glob(str(Path("C:/mlvtmp") / ("lane-%s-*" % card_id))):
        subprocess.run(["git", "-C", str(board_root), "worktree", "remove", p, "--force"],
                        capture_output=True)
        shutil.rmtree(p, ignore_errors=True)
    subprocess.run(["git", "-C", str(board_root), "worktree", "prune"], capture_output=True)


def run_editing_dispatch(tmp_path, queue_items, card_id, extra=(), dry_run=True):
    queue_path = tmp_path / "queue.json"
    queue_path.write_text(json.dumps({"schema": "test", "items": queue_items}))
    args = [
        "pwsh.exe", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
        "-File", str(WORKSTREAM), "-QueuePath", str(queue_path), "-CardId", card_id,
        "-AllowEdits", "-NoLandingProbe", *extra,
    ]
    if dry_run:
        args.append("-DryRun")
    return subprocess.run(args, text=True, capture_output=True, env=editing_dispatch_env(tmp_path))


def test_editing_dispatch_prints_workdir_lane_and_a_full_basesha(tmp_path):
    """Acceptance: a -DryRun dispatch of an eligible product card prints workDir=, lane=sonnet,
    and baseSha=<40 hex> -- baseSha is fork/master resolved at dispatch time in the board repo."""
    dual, head = editing_board(tmp_path)
    proc = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-A")
    item = {"id": "TEST-EDIT-A", "state": "queued", "track": "product", "kind": "product",
            "owner": "sonnet", "priority": 1,
            "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-A.md",
            "procedureSha256": sha256_of(proc)}
    try:
        result = run_editing_dispatch(tmp_path, [item], "TEST-EDIT-A")
        assert result.returncode == 0, result.stdout + result.stderr
        assert "lane=sonnet" in result.stdout, result.stdout
        m = re.search(r"WORKSTREAM: workDir=(\S+)", result.stdout)
        assert m, result.stdout
        m2 = re.search(r"WORKSTREAM: baseSha=([0-9a-f]{40})\b", result.stdout)
        assert m2, result.stdout
        assert m2.group(1) == head
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-A")


def _reuse_card(dual, card_id):
    proc = write_fields_card(dual / "prompts" / "v2", card_id)
    return {"id": card_id, "state": "queued", "track": "product", "kind": "product",
            "owner": "sonnet", "priority": 1,
            "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-%s.md" % card_id,
            "procedureSha256": sha256_of(proc)}


def test_editing_dispatch_reuses_a_stale_branch_with_no_unique_commits_and_moves_it_to_base(tmp_path):
    """A branch left by an earlier attempt, sitting on an OLDER commit that is an ancestor of
    baseSha, must not block `worktree add` forever: it is reused and moved to baseSha, so the
    lane starts from the fresh base, never the stale tip."""
    dual, first = editing_board(tmp_path)
    subprocess.run(["git", "branch", "product/TEST-EDIT-REUSE-1", first], cwd=tmp_path, check=True)
    (tmp_path / "seed2.txt").write_text("more\n")
    subprocess.run(["git", "add", "seed2.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "second"], cwd=tmp_path, check=True)
    head = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "update-ref", "refs/remotes/fork/master", head], cwd=tmp_path, check=True)
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-REUSE-1")], "TEST-EDIT-REUSE-1")
        assert result.returncode == 0, result.stdout + result.stderr
        assert "reusing existing branch product/TEST-EDIT-REUSE-1" in result.stdout, result.stdout
        assert git(tmp_path, "rev-parse", "refs/heads/product/TEST-EDIT-REUSE-1") == head
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-REUSE-1")


def test_editing_dispatch_refuses_an_existing_branch_that_carries_work(tmp_path):
    """A branch with a commit NOT in baseSha holds work; the dispatcher must refuse (exit 6)
    and must not move or overwrite the branch."""
    dual, head = editing_board(tmp_path)
    subprocess.run(["git", "checkout", "-q", "-b", "product/TEST-EDIT-REUSE-2"], cwd=tmp_path, check=True)
    (tmp_path / "work.txt").write_text("lane work\n")
    subprocess.run(["git", "add", "work.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "lane work"], cwd=tmp_path, check=True)
    tip = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "checkout", "-q", "--detach", head], cwd=tmp_path, check=True)
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-REUSE-2")], "TEST-EDIT-REUSE-2")
        assert result.returncode == 6, result.stdout + result.stderr
        assert "REFUSED existing-branch-has-work card=TEST-EDIT-REUSE-2" in result.stdout, result.stdout
        assert git(tmp_path, "rev-parse", "refs/heads/product/TEST-EDIT-REUSE-2") == tip
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-REUSE-2")


def test_continuation_dispatches_onto_a_branch_that_carries_stage_one_work(tmp_path):
    """TOOL-DISPATCHER-NO-CONTINUATION-PATH-1. The board's two-stage packet rule (implement+commit,
    then a FRESH lane to verify+ship) was UNDISPATCHABLE through this dispatcher: a stage-2 lane
    starts from stage 1's commit by construction, and that was always refused. Every stage 2
    therefore went direct via Invoke-Lane and wrote no dispatch-attempt row, which is what made
    Test-ProductRatioGuard report dispatchCoverage=PARTIAL - one of the two arms that hold the
    guard RED. With the tip named, the dispatch proceeds and the branch is NOT rewound."""
    dual, head = editing_board(tmp_path)
    subprocess.run(["git", "checkout", "-q", "-b", "product/TEST-EDIT-CONT-1"], cwd=tmp_path, check=True)
    (tmp_path / "stage1.txt").write_text("stage one work\n")
    subprocess.run(["git", "add", "stage1.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "stage one"], cwd=tmp_path, check=True)
    tip = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "checkout", "-q", "--detach", head], cwd=tmp_path, check=True)
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-CONT-1")],
                                      "TEST-EDIT-CONT-1", extra=("-ContinueFromSha", tip))
        assert result.returncode == 0, result.stdout + result.stderr
        assert "CONTINUATION card=TEST-EDIT-CONT-1" in result.stdout, result.stdout
        assert tip in result.stdout, result.stdout
        # The load-bearing assertion: stage 1's commit survived. A continuation that rewound the
        # branch to baseSha would silently discard the very work it exists to build on.
        assert git(tmp_path, "rev-parse", "refs/heads/product/TEST-EDIT-CONT-1") == tip
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-CONT-1")


def test_continuation_refuses_when_the_branch_moved_since_the_caller_looked(tmp_path):
    """The continuation is content-addressed on purpose. If the branch tip is not the commit the
    caller named, fail closed: continuing onto an unnamed commit is how a dispatch silently builds
    on a stranger's work. A bare -Continue switch could not make this distinction."""
    dual, head = editing_board(tmp_path)
    subprocess.run(["git", "checkout", "-q", "-b", "product/TEST-EDIT-CONT-2"], cwd=tmp_path, check=True)
    (tmp_path / "stage1.txt").write_text("stage one work\n")
    subprocess.run(["git", "add", "stage1.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "stage one"], cwd=tmp_path, check=True)
    stale = git(tmp_path, "rev-parse", "HEAD")
    (tmp_path / "stage1b.txt").write_text("someone else moved it\n")
    subprocess.run(["git", "add", "stage1b.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "a later commit the caller never saw"], cwd=tmp_path, check=True)
    actual = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "checkout", "-q", "--detach", head], cwd=tmp_path, check=True)
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-CONT-2")],
                                      "TEST-EDIT-CONT-2", extra=("-ContinueFromSha", stale))
        assert result.returncode == 6, result.stdout + result.stderr
        assert "REFUSED continuation-sha-mismatch" in result.stdout, result.stdout
        assert git(tmp_path, "rev-parse", "refs/heads/product/TEST-EDIT-CONT-2") == actual
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-CONT-2")


def test_continuation_refuses_a_branch_that_has_diverged_from_base(tmp_path):
    """A continuation EXTENDS the approved base. A branch cut from an older master carries work
    that was never based on what the board approved, and naming its tip must not launder that."""
    dual, first = editing_board(tmp_path)
    subprocess.run(["git", "checkout", "-q", "-b", "product/TEST-EDIT-CONT-3", first], cwd=tmp_path, check=True)
    (tmp_path / "old.txt").write_text("work on an old base\n")
    subprocess.run(["git", "add", "old.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "work on an old base"], cwd=tmp_path, check=True)
    tip = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "checkout", "-q", "--detach", first], cwd=tmp_path, check=True)
    (tmp_path / "moved.txt").write_text("master moved on\n")
    subprocess.run(["git", "add", "moved.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "master moved on"], cwd=tmp_path, check=True)
    newbase = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "update-ref", "refs/remotes/fork/master", newbase], cwd=tmp_path, check=True)
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-CONT-3")],
                                      "TEST-EDIT-CONT-3", extra=("-ContinueFromSha", tip))
        assert result.returncode == 6, result.stdout + result.stderr
        assert "REFUSED continuation-not-descended-from-base" in result.stdout, result.stdout
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-CONT-3")


def test_continuation_refuses_when_the_branch_does_not_exist(tmp_path):
    """Naming a tip on a branch that is not there is a caller error, not a fresh dispatch. Falling
    through to 'create the branch at baseSha' would silently turn a continuation into a stage 1 and
    the lane would find none of the work its packet describes."""
    dual, head = editing_board(tmp_path)
    absent = "0" * 40
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-CONT-4")],
                                      "TEST-EDIT-CONT-4", extra=("-ContinueFromSha", absent))
        assert result.returncode == 6, result.stdout + result.stderr
        assert "REFUSED continuation-branch-absent" in result.stdout, result.stdout
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-CONT-4")


def test_continuation_on_a_branch_with_no_extra_commits_still_checks_the_sha(tmp_path):
    """sol PR #122 R1 BLOCKER. The continuation gate was keyed on the branch carrying commits
    beyond baseSha. A -ContinueFromSha whose branch happened to carry NOTHING beyond base fell
    through to the fresh-dispatch arm: the named sha was never compared and `git branch -f` was
    reached from a continuation invocation. A continuation must never be silently downgraded into
    a fresh dispatch, and must never reach the rewind."""
    dual, first = editing_board(tmp_path)
    subprocess.run(["git", "branch", "product/TEST-EDIT-CONT-5", first], cwd=tmp_path, check=True)
    (tmp_path / "seed2.txt").write_text("more\n")
    subprocess.run(["git", "add", "seed2.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "second"], cwd=tmp_path, check=True)
    head = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "update-ref", "refs/remotes/fork/master", head], cwd=tmp_path, check=True)
    # The branch sits at an ANCESTOR of baseSha, so it carries nothing beyond base - the exact
    # shape that used to bypass the sha comparison.
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-CONT-5")],
                                      "TEST-EDIT-CONT-5", extra=("-ContinueFromSha", "0" * 40))
        assert result.returncode == 6, result.stdout + result.stderr
        assert "REFUSED continuation-sha-mismatch" in result.stdout, result.stdout
        # And the rewind must NOT have happened: the branch is still where it was.
        assert git(tmp_path, "rev-parse", "refs/heads/product/TEST-EDIT-CONT-5") == first
        assert "reusing existing branch" not in result.stdout, result.stdout
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-CONT-5")


def test_continuation_refuses_a_dirty_existing_worktree(tmp_path):
    """sol PR #122 R1 MAJOR. Reuse handed the directory straight to the lane. A tree someone else
    left dirty carries changes the lane did not make and would commit as its own."""
    dual, head = editing_board(tmp_path)
    subprocess.run(["git", "checkout", "-q", "-b", "product/TEST-EDIT-CONT-6"], cwd=tmp_path, check=True)
    (tmp_path / "stage1.txt").write_text("stage one\n")
    subprocess.run(["git", "add", "stage1.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "stage one"], cwd=tmp_path, check=True)
    tip = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "checkout", "-q", "--detach", head], cwd=tmp_path, check=True)
    wt = tmp_path / "wt-cont-6"
    subprocess.run(["git", "worktree", "add", str(wt), "product/TEST-EDIT-CONT-6"],
                   cwd=tmp_path, check=True, capture_output=True)
    (wt / "someone-elses-work.txt").write_text("uncommitted\n")
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-CONT-6")],
                                      "TEST-EDIT-CONT-6", extra=("-ContinueFromSha", tip))
        assert result.returncode == 6, result.stdout + result.stderr
        assert "REFUSED continuation-worktree-dirty" in result.stdout, result.stdout
        assert (wt / "someone-elses-work.txt").exists()
    finally:
        subprocess.run(["git", "worktree", "remove", "--force", str(wt)], cwd=tmp_path,
                       check=False, capture_output=True)
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-CONT-6")


def test_continuation_reuses_a_clean_existing_worktree(tmp_path):
    """The arm none of the round-1 tests exercised: the branch IS checked out somewhere. Stage 1's
    tree carries its build outputs, and making stage 2 rebuild from scratch is most of why the wide
    packets ran out of turns - so a clean, on-tip worktree must be reused, not duplicated."""
    dual, head = editing_board(tmp_path)
    subprocess.run(["git", "checkout", "-q", "-b", "product/TEST-EDIT-CONT-7"], cwd=tmp_path, check=True)
    (tmp_path / "stage1.txt").write_text("stage one\n")
    subprocess.run(["git", "add", "stage1.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "stage one"], cwd=tmp_path, check=True)
    tip = git(tmp_path, "rev-parse", "HEAD")
    subprocess.run(["git", "checkout", "-q", "--detach", head], cwd=tmp_path, check=True)
    wt = tmp_path / "wt-cont-7"
    subprocess.run(["git", "worktree", "add", str(wt), "product/TEST-EDIT-CONT-7"],
                   cwd=tmp_path, check=True, capture_output=True)
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-CONT-7")],
                                      "TEST-EDIT-CONT-7", extra=("-ContinueFromSha", tip))
        assert result.returncode == 0, result.stdout + result.stderr
        assert "reusing-worktree=" in result.stdout, result.stdout
        assert git(tmp_path, "rev-parse", "refs/heads/product/TEST-EDIT-CONT-7") == tip
    finally:
        subprocess.run(["git", "worktree", "remove", "--force", str(wt)], cwd=tmp_path,
                       check=False, capture_output=True)
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-CONT-7")


def test_a_real_refused_dispatch_leaves_a_typed_attempt_receipt(tmp_path):
    """2026-09-14: ~90 PLAY-COUNTERS-CPU run dirs held only lane-prompt.md because a pre-launch
    refusal reached stdout alone. A NON-dry-run refusal must leave dispatch-attempt.json naming
    the cause, and no lane may have started (no lane receipt)."""
    dual, head = editing_board(tmp_path)
    subprocess.run(["git", "checkout", "-q", "-b", "product/TEST-EDIT-ATTEMPT"], cwd=tmp_path, check=True)
    (tmp_path / "work.txt").write_text("lane work\n")
    subprocess.run(["git", "add", "work.txt"], cwd=tmp_path, check=True)
    subprocess.run(["git", "commit", "-qm", "lane work"], cwd=tmp_path, check=True)
    subprocess.run(["git", "checkout", "-q", "--detach", head], cwd=tmp_path, check=True)
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-ATTEMPT")], "TEST-EDIT-ATTEMPT",
                                      dry_run=False)
        assert result.returncode == 6, result.stdout + result.stderr
        run_dirs = glob.glob(str(tmp_path / ".claude-state" / "fleet-runs" / "ws-TEST-EDIT-ATTEMPT-*"))
        assert len(run_dirs) == 1, run_dirs
        attempt = json.loads((Path(run_dirs[0]) / "dispatch-attempt.json").read_text(encoding="utf-8"))
        assert attempt["schema"] == "mlv-app/workstream-dispatch-attempt/v1"
        assert attempt["outcome"] == "refused-before-launch", attempt
        assert attempt["cause"] == "existing-branch-has-work", attempt
        assert attempt["exitCode"] == 6 and attempt["laneReceipts"] == [], attempt
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-ATTEMPT")


def test_a_terminating_error_after_the_run_dir_is_named_still_leaves_an_attempt_receipt(tmp_path):
    """sol PR #111 R1: a THROW is an exit path too. A procedure path that is a directory passes
    Test-Path and then makes Get-FileHash throw - after $runDir is named, before any refusal."""
    dual, head = editing_board(tmp_path)
    (dual / "prompts" / "v2" / "fields-TEST-EDIT-THROW.md").mkdir(parents=True)
    item = {"id": "TEST-EDIT-THROW", "state": "queued", "track": "product", "kind": "product",
            "owner": "sonnet", "priority": 1,
            "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-THROW.md",
            "procedureSha256": "0" * 64}
    try:
        result = run_editing_dispatch(tmp_path, [item], "TEST-EDIT-THROW", dry_run=False)
        assert result.returncode != 0, result.stdout + result.stderr
        run_dirs = glob.glob(str(tmp_path / ".claude-state" / "fleet-runs" / "ws-TEST-EDIT-THROW-*"))
        assert len(run_dirs) == 1, (run_dirs, result.stdout, result.stderr)
        attempt = json.loads((Path(run_dirs[0]) / "dispatch-attempt.json").read_text(encoding="utf-8"))
        assert attempt["outcome"] == "refused-before-launch" and attempt["cause"] == "unhandled-error", attempt
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-THROW")


def test_every_workstream_exit_after_the_run_dir_is_named_writes_an_attempt_receipt():
    """Structural: once $runDir is named, every exit (DryRun included) has a Write-DispatchAttempt
    call within the three lines above it (a worktree-cleanup call may sit between), throws are
    covered by a guarded trap, and both launch paths record 'launched' before and after.
    Behavioural tests cover the real refusal and throw paths; this is the cheap net for new exits."""
    lines = WORKSTREAM.read_text(encoding="utf-8").splitlines()
    start = next(i for i, l in enumerate(lines) if l.startswith("$runDir = Join-Path"))
    unreceipted = []
    for i in range(start, len(lines)):
        if re.match(r"^\s*exit\b", lines[i]):
            # The receipt comes first; at most a cleanup call and its status line may sit between.
            window = [l.strip() for l in lines[i - 3:i]]
            if any("Write-DispatchAttempt" in l for l in window) or "WORKSTREAM: dispatched" in window[-1]:
                continue
            unreceipted.append((i + 1, window[-1]))
    assert not unreceipted, unreceipted
    body = "\n".join(lines)
    assert "if ($DryRun) { return }" not in body
    assert body.count("-Outcome 'dry-run-not-launched'") == 2
    assert "-Cause 'unhandled-error'" in body and re.search(r"^trap \{", body, re.M)
    assert body.count("-Outcome 'launching' -Cause 'lane-starting'") == 2
    assert body.count("-Outcome 'launched' -Cause 'lane-returned'") == 2
    assert "-Outcome 'launched' -Cause 'lane-starting'" not in body
    # sol PR #111 post-merge: 'launched' only after the child returned. Each LaneLaunched assignment
    # must directly follow the $LASTEXITCODE capture inside the launch try, never precede the call.
    launched_at = [i for i, l in enumerate(lines) if l.strip() == "$script:LaneLaunched = $true"]
    assert len(launched_at) == 2, launched_at
    for i in launched_at:
        assert lines[i - 1].strip() == "$laneExit = $LASTEXITCODE", (i + 1, lines[i - 1])
    assert body.count("$script:LaneStarting = $true") == 2
    assert "elseif ($script:LaneStarting) { 'launch-unconfirmed' }" in body


def _extract_ps_function(tmp_path, source, name):
    extractor = tmp_path / ("extract-%s.ps1" % name)
    extractor.write_text(
        "param($Source,$Name)\n$tokens=$null;$errors=$null\n"
        "$ast=[System.Management.Automation.Language.Parser]::ParseFile($Source,[ref]$tokens,[ref]$errors)\n"
        "if($errors.Count){throw 'parse failed'}\n"
        "$f=@($ast.FindAll({param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $Name},$true))\n"
        "if($f.Count -ne 1){throw 'expected one function'}\n$f[0].Extent.Text\n", encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(extractor), "-Source", str(source), "-Name", name],
                         text=True, capture_output=True)
    assert out.returncode == 0, out.stderr
    return out.stdout


def test_an_unwritable_run_dir_spools_a_typed_attempt_receipt(tmp_path):
    """sol PR #111 post-merge: a failed dispatch-attempt.json write was only printed. With the run
    dir unwritable (its parent is a FILE), the receipt must land in the fixed spool instead."""
    fn = _extract_ps_function(tmp_path, WORKSTREAM, "Write-DispatchAttempt")
    blocker = tmp_path / "not-a-dir"
    blocker.write_text("x", encoding="utf-8")
    harness = tmp_path / "spool-harness.ps1"
    harness.write_text(
        "$ErrorActionPreference='Stop'\n"
        "$RepoRoot='" + str(tmp_path).replace("'", "''") + "'\n"
        "$runDir='" + str(blocker / "ws-CARD-1-T").replace("'", "''") + "'\n"
        "$cardId='CARD-1';$cardTrack='product';$Lane='sonnet';$engine='claude';$AllowEdits=$true\n"
        + fn + "\nWrite-DispatchAttempt -Outcome 'refused-before-launch' -Cause 'worktree-add-failed' -ExitCode 3\n",
        encoding="utf-8")
    result = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "dispatch-attempt receipt NOT written" in result.stdout and "spooled=" in result.stdout, result.stdout
    spooled = list((tmp_path / ".claude-state" / "fleet-runs" / "dispatch-attempt-spool").glob("CARD-1-*-refused-before-launch.json"))
    assert len(spooled) == 1, spooled
    rec = json.loads(spooled[0].read_text(encoding="utf-8"))
    assert rec["cause"] == "worktree-add-failed" and rec["exitCode"] == 3 and rec["runDirWriteError"], rec


def test_the_loop_carries_receipt_write_failures_into_its_cycle_receipt(tmp_path):
    extractor = tmp_path / "extract-loop.ps1"
    extractor.write_text("param($Source)\n$tokens=$null;$errors=$null\n"
        "$ast=[System.Management.Automation.Language.Parser]::ParseFile($Source,[ref]$tokens,[ref]$errors)\n"
        "if($errors.Count){throw 'loop parse failed'}\n"
        "$loops=@($ast.FindAll({param($node) $node -is [System.Management.Automation.Language.ForEachStatementAst] -and $node.Variable.VariablePath.UserPath -eq 'track'},$true))\n"
        "if($loops.Count -ne 1){throw 'expected one track loop'}\n$loops[0].Extent.Text\n", encoding="utf-8")
    extracted = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(extractor), "-Source", str(LOOP_SCRIPT)], text=True, capture_output=True)
    assert extracted.returncode == 0, extracted.stderr
    dispatcher = tmp_path / "fake-dispatcher.ps1"
    dispatcher.write_text("param($Track)\nWrite-Output ('WORKSTREAM: track=' + $Track + ' card=C1')\n"
                          "Write-Output 'WORKSTREAM: dispatch-attempt receipt NOT written (disk full) runDir=X spool ALSO failed (disk full)'\nexit 0\n", encoding="ascii")
    harness = tmp_path / "loop-body.ps1"
    harness.write_text("$Tracks=@('product')\n$dispatched=@()\n$skipped=@()\n$receiptWriteFailures=@()\n$MaxDispatchesPerCycle=1\n$DailyBudget=9\n$spentToday=0\n$Dispatcher='"
        + str(dispatcher).replace("'", "''") + "'\n$TimeoutSec=1\n$StaleHours=1\n$Lane=''\n$AllowEdits=$false\n$DryRun=$false\n"
        + extracted.stdout + "\n[ordered]@{dispatched=$dispatched;receiptWriteFailures=$receiptWriteFailures}|ConvertTo-Json -Depth 6 -Compress\n", encoding="utf-8")
    result = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True)
    assert result.returncode == 0, result.stderr
    payload = json.loads(result.stdout.splitlines()[-1])
    failures = payload["receiptWriteFailures"]
    if isinstance(failures, dict):
        failures = [failures]
    assert len(failures) == 1 and "disk full" in failures[0]["line"] and failures[0]["track"] == "product", payload
    assert "receiptWriteFailures = $receiptWriteFailures" in LOOP_SCRIPT.read_text(encoding="utf-8")


def test_editing_dispatch_creates_a_new_branch_when_none_exists(tmp_path):
    dual, head = editing_board(tmp_path)
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, "TEST-EDIT-REUSE-3")], "TEST-EDIT-REUSE-3")
        assert result.returncode == 0, result.stdout + result.stderr
        assert "reusing existing branch" not in result.stdout
        assert git(tmp_path, "rev-parse", "refs/heads/product/TEST-EDIT-REUSE-3") == head
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-REUSE-3")


def test_two_editing_dispatches_get_two_distinct_worktree_paths(tmp_path):
    dual, head = editing_board(tmp_path)
    proc_a = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-B1")
    proc_b = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-B2")
    items = [
        {"id": "TEST-EDIT-B1", "state": "queued", "track": "product", "kind": "product",
         "owner": "sonnet", "priority": 1,
         "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-B1.md",
         "procedureSha256": sha256_of(proc_a)},
        {"id": "TEST-EDIT-B2", "state": "queued", "track": "product", "kind": "product",
         "owner": "sonnet", "priority": 1,
         "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-B2.md",
         "procedureSha256": sha256_of(proc_b)},
    ]
    workdirs = []
    try:
        for card_id in ("TEST-EDIT-B1", "TEST-EDIT-B2"):
            result = run_editing_dispatch(tmp_path, items, card_id)
            assert result.returncode == 0, result.stdout + result.stderr
            m = re.search(r"WORKSTREAM: workDir=(\S+)", result.stdout)
            assert m, result.stdout
            workdirs.append(m.group(1))
        assert workdirs[0] != workdirs[1]
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-B1")
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-B2")


def test_editing_dispatch_refuses_a_codex_lane(tmp_path):
    editing_board(tmp_path)
    item = {"id": "TEST-EDIT-CODEX-1", "state": "queued", "track": "product", "priority": 1}
    result = run_editing_dispatch(tmp_path, [item], "TEST-EDIT-CODEX-1", extra=("-Lane", "luna"))
    assert result.returncode == 6, result.stdout + result.stderr
    assert "REFUSED codex-lane-never-edits" in result.stdout


def test_editing_dispatch_refuses_a_card_with_no_procedure(tmp_path):
    editing_board(tmp_path)
    item = {"id": "TEST-EDIT-NOPROC-1", "state": "queued", "track": "product", "priority": 1}
    result = run_editing_dispatch(tmp_path, [item], "TEST-EDIT-NOPROC-1")
    assert result.returncode == 6, result.stdout + result.stderr
    assert "REFUSED procedure-missing-or-drifted" in result.stdout


def test_editing_dispatch_refuses_a_drifted_procedure_sha(tmp_path):
    dual, head = editing_board(tmp_path)
    proc = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-DRIFT-1")
    item = {"id": "TEST-EDIT-DRIFT-1", "state": "queued", "track": "product", "priority": 1,
            "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-DRIFT-1.md",
            "procedureSha256": "0" * 64}
    result = run_editing_dispatch(tmp_path, [item], "TEST-EDIT-DRIFT-1")
    assert result.returncode == 6, result.stdout + result.stderr
    assert "REFUSED procedure-missing-or-drifted" in result.stdout
    assert sha256_of(proc) != "0" * 64


def test_editing_dispatch_refuses_an_unknown_field(tmp_path):
    dual, head = editing_board(tmp_path)
    proc = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-UNK-1", extra_lines="FOO: a stray field\n")
    item = {"id": "TEST-EDIT-UNK-1", "state": "queued", "track": "product", "priority": 1,
            "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-UNK-1.md",
            "procedureSha256": sha256_of(proc)}
    result = run_editing_dispatch(tmp_path, [item], "TEST-EDIT-UNK-1")
    assert result.returncode == 6, result.stdout + result.stderr
    assert "REFUSED unknown-field" in result.stdout


def read_reservation_rows(dual):
    path = dual / "receipts" / "dispatch-reservations.jsonl"
    if not path.exists():
        return []
    return [json.loads(l) for l in path.read_text(encoding="utf-8").splitlines() if l.strip()]


def test_a_real_editing_dispatch_reserves_before_it_starts_and_charges_after(tmp_path):
    """S76: a 'reserved' row is written BEFORE the process launches and a 'charged' row after,
    sharing one reservationId -- the loop counts only 'reserved' rows for today's spend."""
    dual, head = editing_board(tmp_path)
    proc = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-RES-1")
    item = {"id": "TEST-EDIT-RES-1", "state": "queued", "track": "product", "kind": "product",
            "owner": "sonnet", "priority": 1,
            "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-RES-1.md",
            "procedureSha256": sha256_of(proc)}
    try:
        result = run_editing_dispatch(tmp_path, [item], "TEST-EDIT-RES-1", dry_run=False)
        assert result.returncode == 0, result.stdout + result.stderr
        assert "SHIM: lane=sonnet card=TEST-EDIT-RES-1" in result.stdout, result.stdout
        rows = [r for r in read_reservation_rows(dual) if r["card"] == "TEST-EDIT-RES-1"]
        assert len(rows) == 2, rows
        assert rows[0]["state"] == "reserved", rows
        assert rows[1]["state"] == "charged", rows
        assert rows[0]["reservationId"] == rows[1]["reservationId"]
        # Attempt history is append-only: 'launching' before the child, 'launched' after it returned.
        run_dirs = glob.glob(str(tmp_path / ".claude-state" / "fleet-runs" / "ws-TEST-EDIT-RES-1-*"))
        assert len(run_dirs) == 1, run_dirs
        history = [json.loads(l) for l in (Path(run_dirs[0]) / "dispatch-attempts.jsonl").read_text(encoding="utf-8").splitlines() if l.strip()]
        assert [h["outcome"] for h in history] == ["launching", "launched"], history
        assert history[1]["cause"] == "lane-returned" and history[1]["laneExitCode"] == 0, history
        latest = json.loads((Path(run_dirs[0]) / "dispatch-attempt.json").read_text(encoding="utf-8"))
        assert latest["outcome"] == "launched", latest
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-RES-1")


def test_a_real_dispatch_refuses_when_the_kill_switch_is_armed_immediately_before_start(tmp_path):
    """The kill switch is re-checked immediately before this lane starts, not only once at the
    top of the loop's own cycle -- a long cycle can dispatch several lanes, and the switch may be
    armed between the cycle's check and this particular start."""
    dual, head = editing_board(tmp_path)
    proc = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-KILL-1")
    (dual / "WORKSTREAM-LOOP-DISABLED").write_text("armed for test\n", encoding="utf-8")
    item = {"id": "TEST-EDIT-KILL-1", "state": "queued", "track": "product", "priority": 1,
            "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-KILL-1.md",
            "procedureSha256": sha256_of(proc)}
    try:
        result = run_editing_dispatch(tmp_path, [item], "TEST-EDIT-KILL-1", dry_run=False)
        assert result.returncode == 6, result.stdout + result.stderr
        assert "REFUSED kill-switch-armed" in result.stdout
        assert "SHIM:" not in result.stdout
        assert not [r for r in read_reservation_rows(dual) if r["card"] == "TEST-EDIT-KILL-1"]
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-KILL-1")


def test_kill_switch_armed_mid_run_by_the_lane_itself_blocks_the_next_dispatch(tmp_path):
    """MINOR 3 (sol round-1 review): the test above pre-arms the switch from Python BEFORE either
    dispatch runs, which an early one-time check (e.g. only at the top of a cycle, not
    immediately before each lane's own start) could also satisfy. Here the fake lane shim arms
    the switch itself, from inside what a real lane's own process would be, so only a check that
    re-reads the file at THIS dispatch's own start -- not a cached or once-per-cycle value -- can
    catch it before the second, separate dispatch."""
    dual, head = editing_board(tmp_path, with_lane_shim=False)
    proc_a = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-MIDRUN-A")
    proc_b = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-MIDRUN-B")
    kill_switch = dual / "WORKSTREAM-LOOP-DISABLED"
    shim = dual / "Start-EditingLane.ps1"
    shim.write_text(
        "param([string]$Lane,[string]$PromptFile,[string]$WorkDir,[string]$Card,"
        "[string]$RunDir,[string]$ExtraReadDir,[int]$TimeoutSec)\n"
        "Set-Content -LiteralPath '%s' -Value 'armed mid-run by the lane'\n"
        "Write-Output ('SHIM: lane=' + $Lane + ' card=' + $Card + ' workDir=' + $WorkDir)\n"
        "exit 0\n" % kill_switch.as_posix(),
        encoding="ascii",
    )
    items = [
        {"id": "TEST-EDIT-MIDRUN-A", "state": "queued", "track": "product", "kind": "product",
         "owner": "sonnet", "priority": 1,
         "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-MIDRUN-A.md",
         "procedureSha256": sha256_of(proc_a)},
        {"id": "TEST-EDIT-MIDRUN-B", "state": "queued", "track": "product", "kind": "product",
         "owner": "sonnet", "priority": 1,
         "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-MIDRUN-B.md",
         "procedureSha256": sha256_of(proc_b)},
    ]
    try:
        first = run_editing_dispatch(tmp_path, items, "TEST-EDIT-MIDRUN-A", dry_run=False)
        assert first.returncode == 0, first.stdout + first.stderr
        assert "SHIM: lane=sonnet card=TEST-EDIT-MIDRUN-A" in first.stdout, first.stdout
        assert kill_switch.exists(), "the shim did not arm the switch it was given"

        second = run_editing_dispatch(tmp_path, items, "TEST-EDIT-MIDRUN-B", dry_run=False)
        assert second.returncode == 6, second.stdout + second.stderr
        assert "REFUSED kill-switch-armed" in second.stdout
        assert "SHIM: lane=sonnet card=TEST-EDIT-MIDRUN-B" not in second.stdout
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-MIDRUN-A")
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-MIDRUN-B")


def test_the_reservation_row_exists_before_the_lane_itself_finishes(tmp_path):
    """MINOR 3 (sol round-1 review): appending a 'reserved' row before start and a 'charged' row
    after would also pass a check that only inspects the file once the whole dispatcher process
    has already returned. Here the fake lane shim reads the reservation file FROM INSIDE its own
    run and asserts its 'reserved' row for THIS card is already on disk -- proving the row lands
    before the lane's own process even finishes, not merely before the dispatcher's return."""
    dual, head = editing_board(tmp_path, with_lane_shim=False)
    proc = write_fields_card(dual / "prompts" / "v2", "TEST-EDIT-RESORDER-1")
    reservations = dual / "receipts" / "dispatch-reservations.jsonl"
    shim = dual / "Start-EditingLane.ps1"
    shim.write_text(
        "param([string]$Lane,[string]$PromptFile,[string]$WorkDir,[string]$Card,"
        "[string]$RunDir,[string]$ExtraReadDir,[int]$TimeoutSec)\n"
        "$rows = @()\n"
        "if (Test-Path -LiteralPath '%s') {\n"
        "    $rows = @(Get-Content -LiteralPath '%s' | ForEach-Object { $_ | ConvertFrom-Json })\n"
        "}\n"
        "$mine = @($rows | Where-Object { $_.card -eq $Card -and $_.state -eq 'reserved' })\n"
        "if ($mine.Count -eq 0) { Write-Output 'SHIM: NO-RESERVED-ROW-YET'; exit 1 }\n"
        "Write-Output ('SHIM: lane=' + $Lane + ' card=' + $Card + ' sawReservedRow=' + $mine[0].reservationId)\n"
        "exit 0\n" % (reservations.as_posix(), reservations.as_posix()),
        encoding="ascii",
    )
    item = {"id": "TEST-EDIT-RESORDER-1", "state": "queued", "track": "product", "kind": "product",
            "owner": "sonnet", "priority": 1,
            "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-TEST-EDIT-RESORDER-1.md",
            "procedureSha256": sha256_of(proc)}
    try:
        result = run_editing_dispatch(tmp_path, [item], "TEST-EDIT-RESORDER-1", dry_run=False)
        assert result.returncode == 0, result.stdout + result.stderr
        assert "sawReservedRow=" in result.stdout, result.stdout
        assert "NO-RESERVED-ROW-YET" not in result.stdout
    finally:
        cleanup_lane_worktree(tmp_path, "TEST-EDIT-RESORDER-1")


# --- Invoke-Lane.ps1's own allowlist-required refusal, reachable only if something calls it
# directly instead of going through Start-EditingLane.ps1 -- which is exactly why deliverable 3
# requires EVERY editing dispatch to go through the wrapper.

def test_invoke_lane_refuses_allowedtools_all(tmp_path):
    cmd = (
        "try { & '%s' -Lane sonnet -Prompt 'x' -WorkDir '%s' -AllowEdits -AllowedTools 'ALL' } "
        "catch { $_.Exception.Message }" % (LANE_RUNNER.as_posix(), tmp_path.as_posix())
    )
    result = run_pwsh_command(cmd)
    assert "allowlist-required" in (result.stdout + result.stderr)


def test_invoke_lane_refuses_editing_with_allowedtools_entirely_absent(tmp_path):
    """MINOR 2 (sol round-1 review): the existing test above only covers -AllowedTools 'ALL'.
    The implementation's guard is `IsNullOrWhiteSpace($AllowedTools) -or $AllowedTools -eq 'ALL'`
    -- an `-or` with two independently reachable branches -- and the absent-argument branch
    (which binds $AllowedTools to its default '') had no test of its own until now."""
    cmd = (
        "try { & '%s' -Lane sonnet -Prompt 'x' -WorkDir '%s' -AllowEdits } "
        "catch { $_.Exception.Message }" % (LANE_RUNNER.as_posix(), tmp_path.as_posix())
    )
    result = run_pwsh_command(cmd)
    assert "allowlist-required" in (result.stdout + result.stderr)


# --- Compose-LanePrompt.ps1 / compose-lane-prompt-core.ps1: determinism, PR_STEP literals, ---
# field echo, unknown-field refusal (deliverable 6)

PR_STEP_LANE_CAN_OPEN_PR = (
    'gh pr create -R SuperDimensionalSpaceFortress/MLV-App --head {branch} --title "<card id>: <subject>" '
    '--body "<what, why, red run, green run>"; then print PR-OPENED: <number> as your last line.'
)
PR_STEP_OTHERWISE = (
    'Do NOT call gh. Print PUSHED: {branch} <head sha> as your last line; the dispatcher opens the PR.'
)


def compose(procedure_path, gh_capability, work_dir="C:\\mlvtmp\\lane-x", base_sha="a" * 40,
            run_dir=None, ts="20260101T000000Z"):
    run_dir = run_dir or (Path(procedure_path).parent / "run")
    args = [
        "pwsh.exe", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
        "-File", str(COMPOSE_CLI), "-ProcedurePath", str(procedure_path),
        "-WorkDir", work_dir, "-BaseSha", base_sha, "-RunDir", str(run_dir), "-Ts", ts,
        "-GhCapability", gh_capability,
    ]
    return subprocess.run(args, text=True, capture_output=True)


def test_composition_is_deterministic_byte_for_byte(tmp_path):
    proc = write_fields_card(tmp_path, "DET-1")
    r1 = compose(proc, "lane-can-open-pr")
    r2 = compose(proc, "lane-can-open-pr")
    assert r1.returncode == 0, r1.stdout + r1.stderr
    assert r1.stdout == r2.stdout


def test_composed_fields_prompt_carries_the_lane_can_open_pr_literal_exactly(tmp_path):
    proc = write_fields_card(tmp_path, "PR-STEP-A")
    result = compose(proc, "lane-can-open-pr")
    assert result.returncode == 0, result.stdout + result.stderr
    assert PR_STEP_LANE_CAN_OPEN_PR.format(branch="product/PR-STEP-A") in result.stdout


def test_composed_fields_prompt_carries_the_otherwise_literal_exactly(tmp_path):
    proc = write_fields_card(tmp_path, "PR-STEP-B")
    result = compose(proc, "no-pr-capability")
    assert result.returncode == 0, result.stdout + result.stderr
    assert PR_STEP_OTHERWISE.format(branch="product/PR-STEP-B") in result.stdout


def test_composed_full_card_prompt_carries_the_lane_can_open_pr_literal_exactly(tmp_path):
    card = tmp_path / "card-PR-STEP-C.md"
    card.write_text("# CARD: PR-STEP-C\nSomething.\n{{PR_STEP}}\n", encoding="utf-8")
    result = compose(card, "lane-can-open-pr")
    assert result.returncode == 0, result.stdout + result.stderr
    assert PR_STEP_LANE_CAN_OPEN_PR.format(branch="product/PR-STEP-C") in result.stdout


def test_composed_full_card_prompt_carries_the_otherwise_literal_exactly(tmp_path):
    card = tmp_path / "card-PR-STEP-D.md"
    card.write_text("# CARD: PR-STEP-D\nSomething.\n{{PR_STEP}}\n", encoding="utf-8")
    result = compose(card, "no-pr-capability")
    assert result.returncode == 0, result.stdout + result.stderr
    assert PR_STEP_OTHERWISE.format(branch="product/PR-STEP-D") in result.stdout


def test_every_parsed_field_appears_byte_for_byte_in_the_composed_prompt(tmp_path):
    proc = write_fields_card(tmp_path, "FIELD-ECHO-1")
    text = proc.read_text(encoding="ascii")
    fields = {}
    for line in text.splitlines():
        m = re.match(r"^([A-Z][A-Z0-9_]*):\s?(.*)$", line)
        if m:
            fields[m.group(1)] = m.group(2)
    result = compose(proc, "lane-can-open-pr")
    assert result.returncode == 0, result.stdout + result.stderr
    for label, value in fields.items():
        if label == "CARD_ID":
            continue  # substituted in multiple places; covered implicitly by the branch/title
        assert value in result.stdout, "field %s=%r missing byte-for-byte from composed prompt" % (label, value)


def test_compose_cli_refuses_an_unknown_field(tmp_path):
    proc = write_fields_card(tmp_path, "UNK-CLI-1", extra_lines="ZORP: not a real field\n")
    result = compose(proc, "lane-can-open-pr")
    assert result.returncode == 3, result.stdout + result.stderr
    assert result.stdout.startswith("REFUSED: unknown-field")


# --- Export-PrReviewEvidence.ps1: pinned repo, byte-exact exports, drift refusal, missing --
# required context reported as a failure (deliverable 9)

FAKE_GH_REPO_STRING = "SuperDimensionalSpaceFortress/MLV-App"
# The immutable GitHub repository id the exporter pins (gh api repos/<slug> --jq .id).
FAKE_GH_REPO_ID = "1169162800"

FAKE_GH_SCRIPT = (
    "$stateDir = $env:FAKE_GH_STATE_DIR\n"
    "Add-Content -LiteralPath (Join-Path $stateDir 'call_log.txt') -Value ($args -join '|')\n"
    "function Get-NextLine([string]$Path, [string]$CounterPath) {\n"
    "    $n = 0\n"
    "    if (Test-Path -LiteralPath $CounterPath) { $n = [int](Get-Content -LiteralPath $CounterPath -Raw) }\n"
    "    $n = $n + 1\n"
    "    Set-Content -LiteralPath $CounterPath -Value $n\n"
    "    $lines = @(Get-Content -LiteralPath $Path)\n"
    "    return $lines[$n - 1]\n"
    "}\n"
    "if ($args.Count -ge 2 -and $args[0] -eq 'api' -and $args[1] -eq 'repos/" + FAKE_GH_REPO_STRING + "') {\n"
    "    if ($env:FAKE_GH_REPO_ID -eq 'unreadable') { exit 1 }\n"
    "    if ($env:FAKE_GH_REPO_ID) { Write-Output $env:FAKE_GH_REPO_ID } else { Write-Output '" + FAKE_GH_REPO_ID + "' }\n"
    "    exit 0\n"
    "}\n"
    "if ($args.Count -ge 2 -and $args[0] -eq 'pr' -and $args[1] -eq 'view') {\n"
    "    Write-Output (Get-NextLine (Join-Path $stateDir 'pr_view.jsonl') (Join-Path $stateDir 'pr_view.count'))\n"
    "    exit 0\n"
    "}\n"
    "if ($args.Count -ge 1 -and $args[0] -eq 'api' -and (($args -join ' ') -match 'branches/master/protection')) {\n"
    "    Write-Output (Get-NextLine (Join-Path $stateDir 'protection.jsonl') (Join-Path $stateDir 'protection.count'))\n"
    "    exit 0\n"
    "}\n"
    "if ($args.Count -ge 2 -and $args[0] -eq 'pr' -and $args[1] -eq 'checks') {\n"
    "    Get-Content -LiteralPath (Join-Path $stateDir 'checks.json') -Raw\n"
    "    exit 0\n"
    "}\n"
    "Write-Error ('fake-gh: unrecognized args: ' + ($args -join ' '))\n"
    "exit 1\n"
)


def make_fake_gh(dir_path, pr_view_sequence, protection_sequence, checks_payload):
    state = dir_path / "fake-gh-state"
    state.mkdir()
    (state / "pr_view.jsonl").write_text("\n".join(json.dumps(x) for x in pr_view_sequence), encoding="utf-8")
    (state / "protection.jsonl").write_text("\n".join(json.dumps(x) for x in protection_sequence), encoding="utf-8")
    (state / "checks.json").write_text(json.dumps(checks_payload), encoding="utf-8")
    (state / "call_log.txt").write_text("", encoding="utf-8")
    shim = dir_path / "fake-gh.ps1"
    shim.write_text(FAKE_GH_SCRIPT, encoding="ascii")
    return shim, state


def pr_evidence_repo(tmp_path, with_fork_remote=True):
    """A repo with base/head commits and (by default) a REAL `fork` remote pinned at the base
    commit, so a genuine `git fetch fork` (MAJOR 2, sol round-1 review) succeeds instead of
    silently no-op'ing against a remote that was never more than a manually poked ref.

    The remote is a bare snapshot taken right after the base commit, not an alias to `repo`
    itself: `repo`'s own branch keeps moving (the head commit below), and if `fork` pointed at
    that same path, fetching AFTER the head commit would walk the live branch forward and
    silently repoint `fork/master` at head_sha instead of base_sha.
    """
    repo = tmp_path / "repo"
    repo.mkdir()
    init_repo(repo)
    # Named explicitly, not left to `init.defaultBranch`: the exporter hardcodes `fork/master`,
    # so the fork remote's default branch must actually be called `master` for a real fetch to
    # populate `refs/remotes/fork/master`.
    subprocess.run(["git", "symbolic-ref", "HEAD", "refs/heads/master"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.email", "t@e.com"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.name", "T"], cwd=repo, check=True)
    (repo / "f.txt").write_text("base\n")
    subprocess.run(["git", "add", "-A"], cwd=repo, check=True)
    subprocess.run(["git", "commit", "-qm", "base"], cwd=repo, check=True)
    base_sha = git(repo, "rev-parse", "HEAD")

    if with_fork_remote:
        fork_remote = tmp_path / "fork_remote.git"
        subprocess.run(["git", "clone", "-q", "--bare", str(repo), str(fork_remote)], check=True)
        subprocess.run(["git", "remote", "add", "fork", str(fork_remote)], cwd=repo, check=True)
    # else: no remote named 'fork' at all -- `git fetch fork` fails deterministically (exit 128,
    # "'fork' does not appear to be a git repository"), the fetch-failure case MAJOR 2 covers.

    (repo / "f.txt").write_text("head\n")
    subprocess.run(["git", "commit", "-qam", "head commit"], cwd=repo, check=True)
    head_sha = git(repo, "rev-parse", "HEAD")
    return repo, base_sha, head_sha


def run_exporter(repo, run_dir, gh_shim, state_dir, pr_number=99, repo_id=None):
    env = dict(os.environ)
    env["FAKE_GH_STATE_DIR"] = str(state_dir)
    if repo_id is not None:
        env["FAKE_GH_REPO_ID"] = repo_id
    args = [
        "pwsh.exe", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
        "-File", str(EXPORT_PR_EVIDENCE), "-PrNumber", str(pr_number), "-RunDir", str(run_dir),
        "-RepoRoot", str(repo), "-GhExe", str(gh_shim),
    ]
    return subprocess.run(args, text=True, capture_output=True, env=env)


def test_exporter_pins_the_repository_on_every_gh_call(tmp_path):
    """MAJOR 3 (sol round-1 review): the old assertion only checked that the repository STRING
    occurred SOMEWHERE in the joined argv line, which a repo name appearing in the wrong place
    (or coincidentally inside the API endpoint's path) would also satisfy -- it could false-green
    a `-R` flag that carried the wrong value, or a `gh api` call with no repo pin at all. This
    checks the actual argv TOKEN immediately after `-R` on every `pr view`/`pr checks` call, and
    the exact `repos/<repo>/branches/master/protection` endpoint string on the `gh api` call --
    not a substring hit against the whole line."""
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path)
    run_dir = tmp_path / "run"
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[
            {"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"},
            {"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"},
        ],
        protection_sequence=[["build"], ["build"]],
        checks_payload=[{"name": "build", "state": "SUCCESS", "link": "x"}],
    )
    result = run_exporter(repo, run_dir, shim, state)
    assert result.returncode == 0, result.stdout + result.stderr
    calls = (state / "call_log.txt").read_text(encoding="utf-8").splitlines()
    assert calls, "gh was never invoked"
    saw_pr_call = False
    saw_api_call = False
    saw_id_call = False
    for line in calls:
        tokens = line.split("|")
        if tokens[:2] in (["pr", "view"], ["pr", "checks"]):
            saw_pr_call = True
            assert "-R" in tokens, "no -R flag on a pr view/checks call: %s" % line
            idx = tokens.index("-R")
            assert tokens[idx + 1] == FAKE_GH_REPO_STRING, (
                "the -R flag does not carry the exact pinned repo (got %r): %s" % (tokens[idx + 1], line)
            )
        if tokens[0] == "api" and tokens[1] == "repos/%s" % FAKE_GH_REPO_STRING:
            saw_id_call = True
            assert tokens[2:] == ["--jq", ".id"], "the repository id call carries unexpected args: %s" % line
            continue
        if tokens[0] == "api":
            saw_api_call = True
            endpoint = tokens[1]
            assert endpoint == "repos/%s/branches/master/protection" % FAKE_GH_REPO_STRING, (
                "the gh api endpoint is not the exact pinned repo path: %s" % endpoint
            )
    assert saw_pr_call, "no pr view/checks call was observed"
    assert saw_api_call, "no gh api call was observed"
    assert saw_id_call, "the immutable repository id was never read from the API"


def test_exporter_repo_is_a_hardcoded_pin_not_a_caller_supplied_parameter(tmp_path):
    """MAJOR 3 (sol round-1 review): '-Repo is caller-overridable' was the actual defect behind
    the weak test above -- a parameter with a safe-looking default is still an argv path that can
    carry a different value in. The fix removes the parameter entirely rather than merely
    validating it, so this asserts on the source that no such parameter exists."""
    text = EXPORT_PR_EVIDENCE.read_text(encoding="utf-8")
    # Scoped to the SCRIPT's own param() block, not the internal Get-PrView/Get-RequiredContexts
    # helper functions further down, which legitimately take a $Repo parameter fed from the one
    # pinned script-scope value below -- that is an implementation detail, not a caller-facing
    # argv path. \b so this also does not false-positive on the unrelated [string]$RepoRoot.
    script_param_block = text[text.index("[CmdletBinding()]"):text.index("$ErrorActionPreference")]
    assert not re.search(r"\[string\]\$Repo\b", script_param_block), (
        "the repository is still a caller-settable parameter: %r" % script_param_block
    )
    assert "'%s'" % FAKE_GH_REPO_STRING in text, "the pinned repo is no longer a literal in the source"
    assert "$RepoId = %s" % FAKE_GH_REPO_ID in text, "the pinned repository id is no longer a literal in the source"


def test_exporter_refuses_when_the_repository_id_differs(tmp_path):
    """ORG-MOVE-TRACKED-SLUG-RESIDUE-1: the pin is the immutable repository id. A slug that now
    resolves to a DIFFERENT repository (re-created after a transfer) must refuse closed, before
    any evidence is written and before the first `pr view`."""
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path)
    run_dir = tmp_path / "run"
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[{"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"}] * 2,
        protection_sequence=[["build"], ["build"]],
        checks_payload=[{"name": "build", "state": "SUCCESS", "link": "x"}],
    )
    result = run_exporter(repo, run_dir, shim, state, repo_id="42")
    assert result.returncode == 3, result.stdout + result.stderr
    assert "REFUSED: repo-id-mismatch" in result.stdout
    assert "expected=%s actual=42" % FAKE_GH_REPO_ID in result.stdout
    assert not list(run_dir.glob("pr-*")), "evidence was written for a repository that failed the id pin"
    calls = (state / "call_log.txt").read_text(encoding="utf-8").splitlines()
    assert not any(line.startswith("pr|") for line in calls), "a PR call ran before the id pin passed: %r" % calls


def test_exporter_refuses_when_the_repository_id_is_unreadable(tmp_path):
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path)
    run_dir = tmp_path / "run"
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[{"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"}] * 2,
        protection_sequence=[["build"], ["build"]],
        checks_payload=[{"name": "build", "state": "SUCCESS", "link": "x"}],
    )
    result = run_exporter(repo, run_dir, shim, state, repo_id="unreadable")
    assert result.returncode == 3, result.stdout + result.stderr
    assert "REFUSED: repo-id-unreadable" in result.stdout
    assert not list(run_dir.glob("pr-*"))


def test_repo_slug_literals_agree_across_tools_coordination():
    """repo-slug.ps1 is the one shared definition; the two callers that keep their own literal
    (see repo-slug.ps1 for why) must carry exactly that value."""
    shared = re.search(r"return '([^']+/[^']+)'", (ROOT / "tools" / "coordination" / "repo-slug.ps1").read_text(encoding="utf-8"))
    assert shared, "repo-slug.ps1 no longer returns a slug literal"
    assert shared.group(1) == FAKE_GH_REPO_STRING
    # The EFFECTIVE literal each script talks to, read from its assigning statement (a comment or
    # SYNOPSIS line naming the slug proves nothing: the endpoint itself is what gets called).
    effective = {
        "Export-PrReviewEvidence.ps1": r"^\$Repo = '([^']+)'\s*$",
        "set-required-checks.ps1": r"^\$endpoint = 'repos/([^']+)/branches/master/protection/required_status_checks'\s*$",
    }
    for name, pattern in effective.items():
        text = (ROOT / "tools" / "coordination" / name).read_text(encoding="utf-8")
        found = re.findall(pattern, text, re.M)
        assert found == [shared.group(1)], "%s effective repository literal %r != shared slug" % (name, found)


def test_lane_prompt_template_contract_names_the_shared_slug():
    """product-card-TEMPLATE.md is the text every implementer prompt is composed from, and its
    COMPOSER CONTRACT is where compose-lane-prompt-core.ps1 says the PR_STEP literal comes from
    verbatim: the contract, the remote line and the composer must all carry the shared slug."""
    shared = re.search(r"return '([^']+/[^']+)'", (ROOT / "tools" / "coordination" / "repo-slug.ps1").read_text(encoding="utf-8")).group(1)
    template = (ROOT / "docs" / "lane-prompts" / "v2" / "product-card-TEMPLATE.md").read_text(encoding="utf-8")
    assert "gh pr create -R %s --head {{BRANCH}}" % shared in template
    assert "Remote `fork` = `https://github.com/%s.git`" % shared in template
    hub = (ROOT / "docs" / "lane-prompts" / "v2" / "hub-procedure.md").read_text(encoding="utf-8")
    assert "`-R %s`" % shared in hub and "repos/%s/" % shared in hub
    composer = (ROOT / "tools" / "coordination" / "compose-lane-prompt-core.ps1").read_text(encoding="utf-8")
    assert "'gh pr create -R ' + (Get-MlvRepoSlug) + ' --head {{BRANCH}}" in composer


def extract_json_array_bytes(raw, key):
    """Slice out the raw bytes of a top-level JSON array value for `key` (e.g. b'"checks":
    [...]'), by bracket-balancing rather than reparsing -- so the comparison below is a real
    byte comparison of what was WRITTEN, not a reparse-and-recompare of what was MEANT."""
    marker = ('"%s":' % key).encode("ascii")
    idx = raw.index(marker)
    start = raw.index(b"[", idx)
    depth = 0
    i = start
    while i < len(raw):
        c = raw[i:i + 1]
        if c == b"[":
            depth += 1
        elif c == b"]":
            depth -= 1
            if depth == 0:
                return raw[start:i + 1]
        i += 1
    raise AssertionError("unbalanced [ ] while extracting %r from JSON" % key)


def test_exporter_writes_both_exports_byte_exact(tmp_path):
    """MINOR 1 (sol round-1 review): a test named 'byte exact' that only reparses both files with
    json.loads and compares fields never actually compares a single byte -- BOM, whitespace,
    key ordering or any other byte-level change would still pass. The exporter writes the SAME
    `checks` array into both pr-99-checks.json and pr-99-review.json from the same $checks value,
    so their serialized `checks` bytes must be IDENTICAL; that is asserted here as a real
    raw-bytes comparison, on top of (not instead of) the existing semantic checks."""
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path)
    run_dir = tmp_path / "run"
    checks_payload = [{"name": "build", "state": "SUCCESS", "link": "x"}]
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[
            {"number": 99, "headRefOid": head_sha, "body": "the body", "state": "OPEN"},
            {"number": 99, "headRefOid": head_sha, "body": "the body", "state": "OPEN"},
        ],
        protection_sequence=[["build"], ["build"]],
        checks_payload=checks_payload,
    )
    result = run_exporter(repo, run_dir, shim, state)
    assert result.returncode == 0, result.stdout + result.stderr
    checks_raw = (run_dir / "pr-99-checks.json").read_bytes()
    review_raw = (run_dir / "pr-99-review.json").read_bytes()

    # the actual byte comparison the test's name claims
    checks_bytes = extract_json_array_bytes(checks_raw, "checks")
    review_checks_bytes = extract_json_array_bytes(review_raw, "checks")
    assert checks_bytes == review_checks_bytes, (
        "the 'checks' array is not byte-identical between pr-99-checks.json and "
        "pr-99-review.json: %r != %r" % (checks_bytes, review_checks_bytes)
    )

    checks_doc = json.loads(checks_raw.decode("utf-8"))
    review_doc = json.loads(review_raw.decode("utf-8"))
    assert checks_doc["checks"] == checks_payload
    assert review_doc["number"] == 99
    assert review_doc["stateBefore"] == "OPEN" and review_doc["stateAfter"] == "OPEN"
    assert review_doc["headRefOidBefore"] == head_sha
    assert review_doc["headRefOidAfter"] == head_sha
    assert review_doc["requiredContextsBefore"] == ["build"]
    assert review_doc["requiredContextsAfter"] == ["build"]
    assert review_doc["body"] == "the body"
    assert review_doc["checks"] == checks_payload
    assert review_doc["missingRequiredContexts"] == []


def test_exporter_refuses_when_git_fetch_fails(tmp_path):
    """MAJOR 2 (sol round-1 review): `git fetch fork` used to be piped to Out-Null with its exit
    code never checked, so a fetch failure was indistinguishable from success and the exporter
    proceeded to review whatever objects happened to already be local. `with_fork_remote=False`
    means no remote named 'fork' exists at all, so the fetch fails deterministically."""
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path, with_fork_remote=False)
    run_dir = tmp_path / "run"
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[{"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"}],
        protection_sequence=[["build"]],
        checks_payload=[{"name": "build", "state": "SUCCESS", "link": "x"}],
    )
    result = run_exporter(repo, run_dir, shim, state)
    assert result.returncode != 0
    assert "REFUSED: git-fetch-failed" in result.stdout, result.stdout + result.stderr
    assert not (state / "call_log.txt").read_text(encoding="utf-8").strip(), (
        "gh must never be called after a failed fetch"
    )
    assert not run_dir.exists() or not any(run_dir.iterdir())


def test_exporter_refuses_on_an_empty_head_sha(tmp_path):
    """MAJOR 2 (sol round-1 review): the old `if ($sha) { cat-file -e ... }` SKIPPED the
    commit-existence check entirely for a falsy value, so an empty headRefOid silently passed
    with no object ever verified. An empty or short sha must be a REFUSAL, not a skipped check."""
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path)
    run_dir = tmp_path / "run"
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[{"number": 99, "headRefOid": "", "body": "b", "state": "OPEN"}],
        protection_sequence=[["build"]],
        checks_payload=[{"name": "build", "state": "SUCCESS", "link": "x"}],
    )
    result = run_exporter(repo, run_dir, shim, state)
    assert result.returncode != 0
    assert "REFUSED: pr-sha-invalid field=head" in result.stdout, result.stdout + result.stderr
    assert not (run_dir / "pr-99-checks.json").exists()
    assert not (run_dir / "pr-99-review.json").exists()


def test_exporter_refuses_on_a_non_40_hex_head_sha(tmp_path):
    """MAJOR 2 (sol round-1 review): a short or otherwise malformed value is just as unbindable
    as an empty one -- both must fail the same explicit shape check before any cat-file call."""
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path)
    run_dir = tmp_path / "run"
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[{"number": 99, "headRefOid": "not-a-sha", "body": "b", "state": "OPEN"}],
        protection_sequence=[["build"]],
        checks_payload=[{"name": "build", "state": "SUCCESS", "link": "x"}],
    )
    result = run_exporter(repo, run_dir, shim, state)
    assert result.returncode != 0
    assert "REFUSED: pr-sha-invalid field=head value=not-a-sha" in result.stdout, result.stdout + result.stderr


def test_exporter_refuses_on_head_drift(tmp_path):
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path)
    run_dir = tmp_path / "run"
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[
            {"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"},
            {"number": 99, "headRefOid": "f" * 40, "body": "b", "state": "OPEN"},
        ],
        protection_sequence=[["build"], ["build"]],
        checks_payload=[{"name": "build", "state": "SUCCESS", "link": "x"}],
    )
    result = run_exporter(repo, run_dir, shim, state)
    assert result.returncode != 0
    assert "REFUSED: pr-head-drift" in result.stdout
    assert not (run_dir / "pr-99-checks.json").exists()
    assert not (run_dir / "pr-99-review.json").exists()


def test_exporter_refuses_on_required_context_drift(tmp_path):
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path)
    run_dir = tmp_path / "run"
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[
            {"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"},
            {"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"},
        ],
        protection_sequence=[["build"], ["build", "extra-check"]],
        checks_payload=[{"name": "build", "state": "SUCCESS", "link": "x"}],
    )
    result = run_exporter(repo, run_dir, shim, state)
    assert result.returncode != 0
    assert "REFUSED: required-context-drift" in result.stdout


def test_exporter_reports_a_missing_required_context_as_a_failure(tmp_path):
    """'lint' is required but never ran (absent from checks entirely, not merely non-SUCCESS)
    -- it must be reported, never silently folded into either verdict."""
    repo, base_sha, head_sha = pr_evidence_repo(tmp_path)
    run_dir = tmp_path / "run"
    shim, state = make_fake_gh(
        tmp_path,
        pr_view_sequence=[
            {"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"},
            {"number": 99, "headRefOid": head_sha, "body": "b", "state": "OPEN"},
        ],
        protection_sequence=[["build", "lint"], ["build", "lint"]],
        checks_payload=[{"name": "build", "state": "SUCCESS", "link": "x"}],
    )
    result = run_exporter(repo, run_dir, shim, state)
    assert result.returncode == 0, result.stdout + result.stderr
    review_doc = json.loads((run_dir / "pr-99-review.json").read_text(encoding="utf-8"))
    assert review_doc["missingRequiredContexts"] == ["lint"]
    assert "EXPORT: missing-required-context lint" in result.stdout


# Product ratio admission: disposable history and actual dispatcher fixtures.
import json
import os
import re
import subprocess
from datetime import datetime, timezone
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
RATIO_SOURCE_GUARD = ROOT / "tools" / "coordination" / "Test-ProductRatioGuard.ps1"
RATIO_SOURCE_DISPATCHER = ROOT / "tools" / "coordination" / "Invoke-Workstream.ps1"
RATIO_SOURCE_AS_OF = 2_000_000_000
RATIO_SOURCE_DAY = 86400


def ratio_source_run(*args, cwd=None, env=None):
    return subprocess.run(args, cwd=cwd, env=env, text=True, capture_output=True)


def ratio_source_git(repo, *args, env=None):
    result = ratio_source_run("git", *args, cwd=repo, env=env)
    assert result.returncode == 0, result.stderr
    return result.stdout.strip()


def ratio_source_init_repo(path):
    path.mkdir()
    ratio_source_git(path, "init", "-q", "-b", "master")
    ratio_source_git(path, "config", "user.name", "Ratio Test")
    ratio_source_git(path, "config", "user.email", "ratio@example.invalid")
    return path


def ratio_source_commit(repo, subject, epoch, paths, author_epoch=None):
    for name, text in paths.items():
        target = repo / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8")
    ratio_source_git(repo, "add", "-A")
    env = dict(os.environ)
    env["GIT_COMMITTER_DATE"] = f"@{epoch} +0000"
    env["GIT_AUTHOR_DATE"] = f"@{author_epoch if author_epoch is not None else epoch} +0000"
    ratio_source_git(repo, "commit", "-qm", subject, env=env)
    return ratio_source_git(repo, "rev-parse", "HEAD")


def ratio_source_invoke_guard(repo, *, as_of=RATIO_SOURCE_AS_OF, reservations=None, legacy=None, ref="master"):
    command = [
        "pwsh", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
        "-File", str(RATIO_SOURCE_GUARD), "-RepoRoot", str(repo), "-SourceRef", ref,
        "-AsOfEpoch", str(as_of),
    ]
    if reservations is not None:
        command += ["-ReservationsPath", str(reservations)]
    if legacy is not None:
        command += ["-LegacyDispatchPath", str(legacy)]
    result = ratio_source_run(*command)
    payload = json.loads(result.stdout)
    return result, payload


def ratio_source_populate(repo, count, product_indices, *, start=RATIO_SOURCE_AS_OF - RATIO_SOURCE_DAY):
    for index in range(count):
        path = f"src/p{index}.txt" if index in product_indices else f"docs/d{index}.txt"
        ratio_source_commit(repo, f"commit {index}", start + index, {path: str(index)})


@pytest.mark.parametrize("count,products,expected", [(10, set(range(6)), 0.60), (20, {3}, 0.05)])
def test_ratio_source_product_share_populations(tmp_path, count, products, expected):
    repo = ratio_source_init_repo(tmp_path / "repo")
    ratio_source_populate(repo, count, products)
    _, payload = ratio_source_invoke_guard(repo)
    assert payload["commitPopulation"] == count
    assert payload["productCommitCount"] == len(products)
    assert payload["productShare7d"] == pytest.approx(expected)
    assert payload["verdict"] == "RED"


def test_ratio_source_boundary_committer_date_docs_merge_and_mixed_commit(tmp_path):
    repo = ratio_source_init_repo(tmp_path / "repo")
    ratio_source_commit(repo, "included boundary", RATIO_SOURCE_AS_OF - 7 * RATIO_SOURCE_DAY, {"src/a": "a"}, author_epoch=RATIO_SOURCE_AS_OF - 30 * RATIO_SOURCE_DAY)
    ratio_source_commit(repo, "excluded old", RATIO_SOURCE_AS_OF - 7 * RATIO_SOURCE_DAY - 1, {"src/old": "old"}, author_epoch=RATIO_SOURCE_AS_OF)
    ratio_source_commit(repo, "docs denominator", RATIO_SOURCE_AS_OF - 10, {"docs/readme": "d"})
    ratio_source_commit(repo, "mixed once", RATIO_SOURCE_AS_OF - 9, {"src/m": "m", "docs/m": "m"})
    ratio_source_git(repo, "checkout", "-qb", "side", "HEAD~1")
    ratio_source_commit(repo, "side", RATIO_SOURCE_AS_OF - 8, {"platform/side": "s"})
    ratio_source_git(repo, "checkout", "-q", "master")
    env = dict(os.environ, GIT_COMMITTER_DATE=f"@{RATIO_SOURCE_AS_OF - 7} +0000", GIT_AUTHOR_DATE=f"@{RATIO_SOURCE_AS_OF - 7} +0000")
    ratio_source_git(repo, "merge", "--no-ff", "-qm", "ordinary merge", "side", env=env)
    _, payload = ratio_source_invoke_guard(repo)
    assert payload["commitPopulation"] == 4
    assert payload["productCommitCount"] == 3


def test_ratio_source_future_commit_is_excluded(tmp_path):
    repo = ratio_source_init_repo(tmp_path / "repo")
    ratio_source_commit(repo, "present", RATIO_SOURCE_AS_OF, {"src/a": "a"})
    ratio_source_commit(repo, "future", RATIO_SOURCE_AS_OF + 1, {"src/b": "b"})
    _, payload = ratio_source_invoke_guard(repo)
    assert payload["commitPopulation"] == 1
    assert payload["productCommitCount"] == 1


def test_ratio_source_github_merge_squash_dedup_and_batch_count_once(tmp_path):
    repo = ratio_source_init_repo(tmp_path / "repo")
    ratio_source_commit(repo, "base", RATIO_SOURCE_AS_OF - 100, {"docs/base": "base"})
    ratio_source_git(repo, "checkout", "-qb", "feature")
    ratio_source_commit(repo, "part one", RATIO_SOURCE_AS_OF - 90, {"src/a": "a"})
    ratio_source_commit(repo, "part two", RATIO_SOURCE_AS_OF - 80, {"src/b": "b"})
    ratio_source_git(repo, "checkout", "-q", "master")
    env = dict(os.environ, GIT_COMMITTER_DATE=f"@{RATIO_SOURCE_AS_OF - 70} +0000", GIT_AUTHOR_DATE=f"@{RATIO_SOURCE_AS_OF - 70} +0000")
    ratio_source_git(repo, "merge", "--no-ff", "-qm", "Merge pull request #91 from example/batch", "feature", env=env)
    ratio_source_commit(repo, "squashed product (#92)", RATIO_SOURCE_AS_OF - 60, {"platform/c": "c"})
    _, payload = ratio_source_invoke_guard(repo)
    assert payload["recognizedProductPrIds"] == [91, 92]
    assert payload["recognizedProductPrCount"] == 2


def test_ratio_source_unknown_product_landing_nulls_rate(tmp_path):
    repo = ratio_source_init_repo(tmp_path / "repo")
    ratio_source_commit(repo, "direct product landing", RATIO_SOURCE_AS_OF - 2, {"src/a": "a"})
    reservations = tmp_path / "reservations.jsonl"
    reservations.write_text(json.dumps({"state": "reserved", "recordedUtc": datetime.fromtimestamp(RATIO_SOURCE_AS_OF - 1, timezone.utc).isoformat()}) + "\n")
    _, payload = ratio_source_invoke_guard(repo, reservations=reservations)
    assert payload["unrecognizedProductLandings"]
    assert payload["dispatchesPerLandedProductPr7dLowerBound"] is None
    assert "UNAVAILABLE_LANDING_PROVENANCE" in payload["reasons"]


def test_ratio_source_missing_and_malformed_observations_are_partial_red(tmp_path):
    repo = ratio_source_init_repo(tmp_path / "repo")
    ratio_source_commit(repo, "docs", RATIO_SOURCE_AS_OF - 1, {"docs/a": "a"})
    missing = tmp_path / "missing"
    _, absent = ratio_source_invoke_guard(repo, reservations=missing, legacy=missing)
    assert absent["dispatchCoverage"] == "PARTIAL"
    assert absent["dispatchesObserved"] == 0
    assert absent["verdict"] == "RED"
    bad = tmp_path / "bad.jsonl"
    bad.write_text("not-json\n")
    _, malformed = ratio_source_invoke_guard(repo, reservations=bad, legacy=missing)
    assert malformed["malformedDispatchRows"] == 1
    assert malformed["verdict"] == "RED"
    assert "ERROR_DISPATCH_EVIDENCE_MALFORMED" in malformed["reasons"]


def test_ratio_source_reservations_take_precedence_and_are_not_combined_with_legacy(tmp_path):
    repo = ratio_source_init_repo(tmp_path / "repo")
    ratio_source_commit(repo, "docs", RATIO_SOURCE_AS_OF - 1, {"docs/a": "a"})
    stamp = datetime.fromtimestamp(RATIO_SOURCE_AS_OF - 1, timezone.utc).isoformat()
    reservations = tmp_path / "reservations.jsonl"
    legacy = tmp_path / "legacy.jsonl"
    reservations.write_text(json.dumps({"state": "reserved", "recordedUtc": stamp}) + "\n")
    legacy.write_text("\n".join(json.dumps({"dispatchedUtc": stamp}) for _ in range(4)) + "\n")
    _, payload = ratio_source_invoke_guard(repo, reservations=reservations, legacy=legacy)
    assert payload["dispatchEvidenceSource"] == "dispatch-reservations"
    assert payload["dispatchesObserved"] == 1


def test_ratio_source_invalid_ref_and_invalid_repo_are_error_exit_3(tmp_path):
    repo = ratio_source_init_repo(tmp_path / "repo")
    ratio_source_commit(repo, "base", RATIO_SOURCE_AS_OF - 1, {"docs/a": "a"})
    result, payload = ratio_source_invoke_guard(repo, ref="missing")
    assert result.returncode == 3
    assert payload["verdict"] == "ERROR"
    assert payload["errorCode"] == "ERROR_REF_UNRESOLVED"
    invalid = tmp_path / "not-repo"
    invalid.mkdir()
    result, payload = ratio_source_invoke_guard(invalid)
    assert result.returncode == 3
    assert payload["verdict"] == "ERROR"


def ratio_source_extract_decision_function(tmp_path):
    source = RATIO_SOURCE_GUARD.read_text(encoding="utf-8")
    match = re.search(r"(?ms)^function New-Decision \{.*?^\}", source)
    assert match
    script = tmp_path / "decision.ps1"
    script.write_text("param([double]$Rate)\n" + match.group(0) + "\nNew-Decision -ProductShare 0.6 -Coverage COMPLETE -EvidenceAvailable $true -ProvenanceComplete $true -HasProductLandings $true -DispatchRate $Rate | ConvertTo-Json -Compress\n", encoding="utf-8")
    return script


def test_ratio_source_synthetic_complete_decision_green_at_four_and_red_above(tmp_path):
    script = ratio_source_extract_decision_function(tmp_path)
    green = ratio_source_run("pwsh", "-NoProfile", "-File", str(script), "-Rate", "4")
    red = ratio_source_run("pwsh", "-NoProfile", "-File", str(script), "-Rate", "4.01")
    assert json.loads(green.stdout)["verdict"] == "GREEN"
    assert json.loads(red.stdout)["verdict"] == "RED"
    assert "RED_DISPATCH_RATE" in json.loads(red.stdout)["reasons"]


def test_ratio_source_caller_has_helper_at_both_post_kill_pre_reservation_seams():
    source = RATIO_SOURCE_DISPATCHER.read_text(encoding="utf-8")
    assert source.count("function Test-RatioDispatchPermission") == 1
    assert source.count("$ratioExit = Test-RatioDispatchPermission -Kind $cardKind") == 2
    for match in re.finditer(r"\$ratioExit = Test-RatioDispatchPermission -Kind \$cardKind", source):
        prefix = source[:match.start()]
        suffix = source[match.end():]
        assert prefix.rfind("if (Test-KillSwitchArmed)") > prefix.rfind("if ($DryRun)")
        assert suffix.find("Write-DispatchReservation") >= 0
        assert suffix.find("Write-DispatchReservation") < suffix.find("& pwsh")


def ratio_source_make_fake_guard(path, verdict, reasons=None, rate=None, malformed=False):
    rate = 4 if rate is None else rate
    payload = ratio_guard_payload(
        dispatchesPerLandedProductPr7dLowerBound=rate, dispatchesObserved=int(rate),
        dispatchCoverage="COMPLETE" if verdict == "GREEN" else "PARTIAL",
        verdict=verdict, reasons=reasons or [],
        errorCode="ERROR_GIT_HISTORY" if verdict == "ERROR" else None,
    )
    body = "Write-Output 'not-json'" if malformed else "Write-Output '" + json.dumps(payload, separators=(",", ":")) + "'"
    path.write_text(body + "\nexit " + ("3" if verdict == "ERROR" else "0") + "\n", encoding="utf-8")


def test_ratio_source_caller_helper_routing_and_malformed_output(tmp_path):
    source = RATIO_SOURCE_DISPATCHER.read_text(encoding="utf-8")
    match = re.search(r"(?ms)^function Test-RatioDispatchPermission \{.*?^\}", source)
    assert match
    harness = tmp_path / "harness.ps1"
    guard = tmp_path / "guard.ps1"
    harness.write_text("param($Guard,$Kind)\n$ProductRatioGuard=$Guard\n$RepoRoot='x'\n" + match.group(0) + "\nexit (Test-RatioDispatchPermission -Kind $Kind)\n", encoding="utf-8")
    for kind, expected in [("product", 0), ("playback", 0), ("factory", 6), ("", 6)]:
        ratio_source_make_fake_guard(guard, "RED", ["RED_DISPATCH_COVERAGE_PARTIAL"])
        result = ratio_source_run("pwsh", "-NoProfile", "-File", str(harness), "-Guard", str(guard), "-Kind", kind)
        assert result.returncode == expected
    ratio_source_make_fake_guard(guard, "ERROR", ["ERROR_GIT_HISTORY"])
    assert ratio_source_run("pwsh", "-NoProfile", "-File", str(harness), "-Guard", str(guard), "-Kind", "product").returncode == 3
    ratio_source_make_fake_guard(guard, "GREEN")
    assert ratio_source_run("pwsh", "-NoProfile", "-File", str(harness), "-Guard", str(guard), "-Kind", "factory").returncode == 0
    ratio_source_make_fake_guard(guard, "RED", malformed=True)
    assert ratio_source_run("pwsh", "-NoProfile", "-File", str(harness), "-Guard", str(guard), "-Kind", "product").returncode == 3


def test_ratio_source_dry_run_precedes_reservation_and_launch_in_both_paths():
    source = RATIO_SOURCE_DISPATCHER.read_text(encoding="utf-8")
    read_only = source[source.index("if (-not $AllowEdits)"):source.index("# ==================================================================== editing dispatch")]
    editing = source[source.index("# ==================================================================== editing dispatch"):]
    assert read_only.index("if ($DryRun)") < read_only.index("Write-DispatchReservation") < read_only.index("& pwsh")
    assert editing.index("if ($DryRun)") < editing.index("Write-DispatchReservation") < editing.index("& pwsh")


def test_ratio_source_dispatch_timestamp_boundaries_preserve_explicit_offsets(tmp_path):
    repo=ratio_source_init_repo(tmp_path/'repo')
    ratio_source_commit(repo,'base',RATIO_SOURCE_AS_OF-2,{'docs/base':'base'})
    records=[]
    for epoch in [RATIO_SOURCE_AS_OF-7*RATIO_SOURCE_DAY-1,RATIO_SOURCE_AS_OF-7*RATIO_SOURCE_DAY,RATIO_SOURCE_AS_OF,RATIO_SOURCE_AS_OF+1]:
        records.append({'state':'reserved','recordedUtc':datetime.fromtimestamp(epoch,timezone.utc).isoformat()})
    path=tmp_path/'reservations.jsonl'
    path.write_text('\n'.join(json.dumps(x) for x in records)+'\n')
    result,payload=ratio_source_invoke_guard(repo,reservations=path)
    assert result.returncode==0,result.stderr
    assert payload['dispatchesObserved']==2 and payload['malformedDispatchRows']==0


def test_ratio_source_old_history_does_not_spawn_a_process_per_commit(tmp_path):
    repo=ratio_source_init_repo(tmp_path/'repo')
    ratio_source_populate(repo,30,set(),start=RATIO_SOURCE_AS_OF-30*RATIO_SOURCE_DAY)
    ratio_source_commit(repo,'current',RATIO_SOURCE_AS_OF,{'src/current':'current'})
    trace=tmp_path/'git-trace.jsonl'
    env=dict(os.environ,GIT_TRACE2_EVENT=str(trace))
    result=ratio_source_run('pwsh','-NoProfile','-File',str(RATIO_SOURCE_GUARD),'-RepoRoot',str(repo),'-SourceRef','master','-AsOfEpoch',str(RATIO_SOURCE_AS_OF),env=env)
    assert result.returncode==0,result.stderr
    assert json.loads(result.stdout)['commitPopulation']==1
    starts=[json.loads(line) for line in trace.read_text().splitlines() if json.loads(line).get('event')=='start']
    assert len(starts)<=8,[(x.get('argv')) for x in starts]



# Prefix every addition to avoid collisions with the existing guardrail helpers.
RATIO_GUARD = ROOT / "tools" / "coordination" / "Test-ProductRatioGuard.ps1"
RATIO_WORKSTREAM = ROOT / "tools" / "coordination" / "Invoke-Workstream.ps1"
RATIO_LOOP = ROOT / "tools" / "coordination" / "Invoke-WorkstreamLoop.ps1"


def ratio_guard_payload(**overrides):
    payload = {
        "schema": "mlv-app/product-ratio-guard/v1",
        "asOfUtc": "2033-05-18T03:33:20.0000000Z",
        "windowStartUtc": "2033-05-11T03:33:20.0000000Z",
        "windowEndUtc": "2033-05-18T03:33:20.0000000Z",
        "sourceRef": "fork/master",
        "sourceSha": "1" * 40,
        "commitPopulation": 10,
        "productCommitCount": 6,
        "productShare7d": 0.6,
        "productShareThreshold": 0.5,
        "recognizedProductPrCount": 1,
        "recognizedProductPrIds": [101],
        "unrecognizedProductLandings": [],
        "landingProvenanceComplete": True,
        "hasProductLandings": True,
        "dispatchEvidenceSource": "dispatch-reservations",
        "dispatchCoverage": "PARTIAL",
        "dispatchEvidenceAvailable": True,
        "dispatchesObserved": 5,
        "malformedDispatchRows": 0,
        "dispatchesPerLandedProductPr7dLowerBound": 5.0,
        "dispatchRateThreshold": 4.0,
        "verdict": "RED",
        "reasons": ["RED_DISPATCH_COVERAGE_PARTIAL", "RED_DISPATCH_RATE"],
        "errorCode": None,
    }
    payload.update(overrides)
    return payload


def ratio_write_guard(path, payload, exit_code=0, raw=None):
    text = raw if raw is not None else json.dumps(payload, separators=(",", ":"))
    path.write_text("Write-Output '" + text.replace("'", "''") + "'\nexit %d\n" % exit_code, encoding="utf-8")


def ratio_extract_helper(tmp_path):
    source = RATIO_WORKSTREAM.read_text(encoding="utf-8")
    match = re.search(r"(?ms)^function Test-RatioDispatchPermission \{.*?^\}", source)
    assert match
    harness = tmp_path / "ratio-helper.ps1"
    harness.write_text("param($Guard,$Kind)\n$ProductRatioGuard=$Guard\n$RepoRoot='x'\n" + match.group(0) + "\nexit (Test-RatioDispatchPermission -Kind $Kind)\n", encoding="utf-8")
    return harness


def ratio_run_helper(tmp_path, payload, kind="factory", exit_code=0, raw=None):
    helper = ratio_extract_helper(tmp_path)
    guard = tmp_path / "ratio-fake-guard.ps1"
    ratio_write_guard(guard, payload, exit_code=exit_code, raw=raw)
    return subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(helper), "-Guard", str(guard), "-Kind", kind], text=True, capture_output=True)


def test_ratio_dispatch_read_failure_is_named_partial_red_and_never_uses_legacy(tmp_path):
    repo = ratio_source_init_repo(tmp_path / "repo")
    ratio_source_commit(repo, "docs", 2_000_000_000 - 2, {"docs/a": "a"})
    ratio_source_commit(repo, "fix product (#101)", 2_000_000_000 - 1, {"src/a": "a"})
    reservations = tmp_path / "reservations"
    reservations.mkdir()
    legacy = tmp_path / "legacy.jsonl"
    legacy.write_text(json.dumps({"dispatchedUtc": "2033-05-18T03:33:19+00:00"}) + "\n", encoding="utf-8")
    command = ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(RATIO_GUARD), "-RepoRoot", str(repo), "-SourceRef", "master", "-AsOfEpoch", "2000000000", "-ReservationsPath", str(reservations), "-LegacyDispatchPath", str(legacy)]
    result = subprocess.run(command, text=True, capture_output=True)
    assert result.returncode == 0, result.stderr
    payload = json.loads(result.stdout)
    assert payload["dispatchEvidenceSource"] == "unavailable"
    assert payload["dispatchCoverage"] == "PARTIAL"
    assert payload["dispatchEvidenceAvailable"] is False
    assert payload["dispatchesObserved"] == 0
    assert payload["recognizedProductPrIds"] == [101]
    assert payload["dispatchesPerLandedProductPr7dLowerBound"] is None
    assert payload["malformedDispatchRows"] == 0
    assert payload["verdict"] == "RED"
    assert "UNAVAILABLE_DISPATCH_EVIDENCE" in payload["reasons"]


@pytest.mark.parametrize("rate, expected", [(0.0, 3), (None, 0)])
def test_ratio_unavailable_evidence_requires_null_rate_for_product_admission(tmp_path, rate, expected):
    payload = ratio_guard_payload(dispatchEvidenceSource="unavailable",
        dispatchEvidenceAvailable=False, dispatchesObserved=0,
        dispatchesPerLandedProductPr7dLowerBound=rate,
        reasons=["UNAVAILABLE_DISPATCH_EVIDENCE", "RED_DISPATCH_COVERAGE_PARTIAL"])
    assert ratio_run_helper(tmp_path, payload, kind="product").returncode == expected


def test_ratio_empty_window_has_null_share_and_valid_red_is_typed_allowed(tmp_path):
    payload = ratio_guard_payload(commitPopulation=0, productCommitCount=0, productShare7d=None, recognizedProductPrCount=0, recognizedProductPrIds=[], hasProductLandings=False, dispatchesObserved=0, dispatchesPerLandedProductPr7dLowerBound=None, reasons=["RED_PRODUCT_SHARE", "RED_DISPATCH_COVERAGE_PARTIAL", "NO_PRODUCT_LANDINGS"])
    assert ratio_run_helper(tmp_path, payload, kind="product").returncode == 0
    assert ratio_run_helper(tmp_path, payload, kind="playback").returncode == 0
    assert ratio_run_helper(tmp_path, payload, kind="factory").returncode == 6


@pytest.mark.parametrize("mutation", [
    {"dispatchCoverage": "MAYBE"},
    {"verdict": "AMBER"},
    {"commitPopulation": "10"},
    {"productShare7d": float("nan")},
    {"productShare7d": 1.2},
    {"productCommitCount": 7},
    {"recognizedProductPrCount": 2},
    {"landingProvenanceComplete": False},
    {"dispatchEvidenceAvailable": False},
    {"unexpected": True},
    {"productShare7d": "0.6"},
    {"productShare7d": None, "productCommitCount": 0},
    {"productShareThreshold": "0.5"},
    {"dispatchRateThreshold": None},
    {"dispatchesPerLandedProductPr7dLowerBound": "5"},
    {"sourceSha": "not-a-sha"},
])
def test_ratio_unknown_types_ranges_and_count_contradictions_fail_closed(tmp_path, mutation):
    payload = ratio_guard_payload()
    payload.update(mutation)
    assert ratio_run_helper(tmp_path, payload, kind="product").returncode == 3


def test_ratio_contradictory_green_fails_closed_and_complete_green_passes(tmp_path):
    green = ratio_guard_payload(dispatchCoverage="COMPLETE", dispatchesObserved=4, dispatchesPerLandedProductPr7dLowerBound=4.0, verdict="GREEN", reasons=[])
    assert ratio_run_helper(tmp_path, green, kind="factory").returncode == 0
    partial = dict(green, dispatchCoverage="PARTIAL")
    assert ratio_run_helper(tmp_path, partial, kind="factory").returncode == 3
    missing_provenance = dict(green, landingProvenanceComplete=False)
    assert ratio_run_helper(tmp_path, missing_provenance, kind="factory").returncode == 3


def test_ratio_error_exit_three_blocks_every_kind(tmp_path):
    payload = ratio_guard_payload(sourceSha="", commitPopulation=0, productCommitCount=0, productShare7d=None, recognizedProductPrCount=0, recognizedProductPrIds=[], landingProvenanceComplete=False, hasProductLandings=False, dispatchEvidenceSource="unavailable", dispatchEvidenceAvailable=False, dispatchesObserved=0, dispatchesPerLandedProductPr7dLowerBound=None, verdict="ERROR", reasons=["ERROR_GIT_HISTORY"], errorCode="ERROR_GIT_HISTORY")
    for kind in ("factory", "product", "playback", ""):
        assert ratio_run_helper(tmp_path, payload, kind=kind, exit_code=3).returncode == 3


def ratio_full_dispatch_board(tmp_path, guard_payload, use_real_guard=False):
    dual, _ = editing_board(tmp_path, with_lane_shim=True)
    guard = tmp_path / "fake-product-ratio-guard.ps1"
    ratio_write_guard(guard, guard_payload)
    # The dispatcher resolves the guard beside itself; use a copied dispatcher plus fake guard,
    # while retaining fake lane/wrapper fixtures and a synthetic queue.
    tool_dir = tmp_path / "tools" / "coordination"
    tool_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(RATIO_WORKSTREAM, tool_dir / "Invoke-Workstream.ps1")
    shutil.copy2(RATIO_GUARD if use_real_guard else guard, tool_dir / "Test-ProductRatioGuard.ps1")
    for dependency in ("landing-probe.ps1", "compose-lane-prompt-core.ps1", "repo-slug.ps1", "Retire-LaneWorktree.ps1", "lane-fsmonitor.ps1",
                       "Get-DoctrineBrief.ps1", "get_doctrine_brief.py"):
        shutil.copy2(RATIO_WORKSTREAM.parent / dependency, tool_dir / dependency)
    # get_doctrine_brief.py honours a fixture only inside the fixtures/ beside itself, so the
    # copied getter needs its own copy of the offline tree (the env is pointed at it below).
    shutil.copytree(RATIO_WORKSTREAM.parent / "fixtures" / "doctrine-offline",
                    tool_dir / "fixtures" / "doctrine-offline")
    (tool_dir / "Invoke-Lane.ps1").write_text("param($Lane,$PromptFile,$Card,$RunDir,$TimeoutSec)\nWrite-Output 'RATIO_FAKE_LANE'\nexit 0\n", encoding="ascii")
    (tool_dir / "Export-PrReviewEvidence.ps1").write_text("exit 0\n", encoding="ascii")
    return dual, tool_dir / "Invoke-Workstream.ps1"


@pytest.mark.parametrize("use_real_guard", [False, True])
def test_ratio_full_dispatcher_read_only_and_editing_apply_valid_red(tmp_path, use_real_guard):
    red = ratio_guard_payload()
    dual, dispatcher = ratio_full_dispatch_board(tmp_path, red, use_real_guard=use_real_guard)
    procedure = write_fields_card(dual / "prompts" / "v2", "RATIO-EDIT-PRODUCT")
    factory_procedure = write_fields_card(dual / "prompts" / "v2", "RATIO-EDIT-FACTORY")
    queue = tmp_path / "queue.json"
    items = [
        {"id": "RATIO-READ-PRODUCT", "state": "queued", "track": "product", "kind": "product", "owner": "sonnet", "priority": 1},
        {"id": "RATIO-READ-FACTORY", "state": "queued", "track": "factory", "kind": "factory", "owner": "sonnet", "priority": 1},
        {"id": "RATIO-EDIT-PRODUCT", "state": "queued", "track": "product", "kind": "product", "owner": "sonnet", "priority": 1, "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-RATIO-EDIT-PRODUCT.md", "procedureSha256": sha256_of(procedure)},
        {"id": "RATIO-EDIT-FACTORY", "state": "queued", "track": "factory", "kind": "factory", "owner": "sonnet", "priority": 1, "procedure": ".claude-state/coordination/dual-lane/prompts/v2/fields-RATIO-EDIT-FACTORY.md", "procedureSha256": sha256_of(factory_procedure)},
    ]
    queue.write_text(json.dumps({"schema": "test", "items": items}), encoding="utf-8")
    queue_before = queue.read_bytes()
    base = ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(dispatcher), "-QueuePath", str(queue), "-NoLandingProbe", "-TimeoutSec", "1"]
    env = editing_dispatch_env(tmp_path)
    env["MLV_DOCTRINE_FIXTURE_ROOT"] = str(dispatcher.parent / "fixtures" / "doctrine-offline")
    read_product = subprocess.run(base + ["-CardId", "RATIO-READ-PRODUCT"], text=True, capture_output=True, env=env)
    read_factory = subprocess.run(base + ["-CardId", "RATIO-READ-FACTORY"], text=True, capture_output=True, env=env)
    try:
        edit_product = subprocess.run(base + ["-CardId", "RATIO-EDIT-PRODUCT", "-AllowEdits"], text=True, capture_output=True, env=env)
        edit_factory = subprocess.run(base + ["-CardId", "RATIO-EDIT-FACTORY", "-AllowEdits"], text=True, capture_output=True, env=env)
        assert read_product.returncode == 0 and "RATIO_FAKE_LANE" in read_product.stdout, read_product.stdout + read_product.stderr
        assert read_factory.returncode == 6 and "REFUSED ratio-guard-red kind=factory" in read_factory.stdout
        assert edit_product.returncode == 0 and "SHIM: lane=sonnet card=RATIO-EDIT-PRODUCT" in edit_product.stdout, edit_product.stdout + edit_product.stderr
        assert edit_factory.returncode == 6 and "REFUSED ratio-guard-red kind=factory" in edit_factory.stdout, edit_factory.stdout + edit_factory.stderr
        assert queue.read_bytes() == queue_before
        reserved = [json.loads(line) for line in (dual / "receipts" / "dispatch-reservations.jsonl").read_text().splitlines() if json.loads(line)["state"] == "reserved"]
        assert {row["card"] for row in reserved} == {"RATIO-READ-PRODUCT", "RATIO-EDIT-PRODUCT"}
        assert len(reserved) == 2
    finally:
        cleanup_lane_worktree(tmp_path, "RATIO-EDIT-PRODUCT")
        cleanup_lane_worktree(tmp_path, "RATIO-EDIT-FACTORY")


def test_ratio_actual_loop_foreach_body_skips_factory_exit_six_then_counts_product_zero(tmp_path):
    extractor = tmp_path / "extract-ratio-loop.ps1"
    extractor.write_text("param($Source)\n$tokens=$null;$errors=$null\n"
        "$ast=[System.Management.Automation.Language.Parser]::ParseFile($Source,[ref]$tokens,[ref]$errors)\n"
        "if($errors.Count){throw 'loop parse failed'}\n"
        "$loops=@($ast.FindAll({param($node) $node -is [System.Management.Automation.Language.ForEachStatementAst] -and $node.Variable.VariablePath.UserPath -eq 'track'},$true))\n"
        "if($loops.Count -ne 1){throw 'expected one track loop'}\n$loops[0].Extent.Text\n", encoding="utf-8")
    extracted = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(extractor), "-Source", str(RATIO_LOOP)], text=True, capture_output=True)
    assert extracted.returncode == 0, extracted.stderr
    body = extracted.stdout
    dispatcher = tmp_path / "ratio-fake-dispatcher.ps1"
    dispatcher.write_text("param($Track)\nif($Track -eq 'factory'){ Write-Output 'WORKSTREAM: REFUSED ratio-guard-red kind=factory'; exit 6 }; Write-Output ('WORKSTREAM: track=' + $Track + ' card=RATIO-NEXT'); exit 0\n", encoding="ascii")
    harness = tmp_path / "ratio-loop-body.ps1"
    harness.write_text("$Tracks=@('factory','product')\n$dispatched=@()\n$skipped=@()\n$MaxDispatchesPerCycle=1\n$DailyBudget=9\n$spentToday=0\n$Dispatcher='" + str(dispatcher).replace("'", "''") + "'\n$TimeoutSec=1\n$StaleHours=1\n$Lane=''\n$AllowEdits=$false\n$DryRun=$false\n" + body + "\n[ordered]@{dispatched=$dispatched;skipped=$skipped}|ConvertTo-Json -Depth 6 -Compress\n", encoding="utf-8")
    result = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True)
    assert result.returncode == 0, result.stderr
    payload = json.loads(result.stdout.splitlines()[-1])
    assert [row["track"] for row in payload["dispatched"]] == ["product"]
    assert payload["skipped"][0]["track"] == "factory"
    assert payload["skipped"][0]["reason"] == "exit-6"


# --- the refund rule: a dispatch that FAILED and spent NOTHING is refunded ------------------
# Measured 2026-09-05: two of twelve dispatches hit HTTP 429 "You've hit your session limit",
# and the loop then halted the rest of the UTC day at "daily budget exhausted (12/12)" having
# done ten units of work. The budget caps CONSUMPTION, not success -- so the test is
# costUsd == 0, NOT "it failed": CITE-TXN-1 failed after burning USD 2.24 and must still be
# charged, or the loop gets to spend the same money twice. And costReported must be TRUE,
# because an unreported cost read as free is the permissive branch of a fail-open.

LOOP_SCRIPT = ROOT / "tools" / "coordination" / "Invoke-WorkstreamLoop.ps1"


def test_the_dispatch_log_records_the_lane_spend_beside_its_exit_code():
    # Keep operator-visible spend in the legacy log. Budget authority is the
    # reservation ledger plus the bound receipt, not these copied log fields.
    body = WORKSTREAM.read_text(encoding="utf-8")
    assert "laneCostUsd" in body, "dispatch-log row does not carry the lane cost"
    assert "laneCostReported" in body, "dispatch-log row does not carry cost reportedness"


def test_an_unreadable_receipt_leaves_the_cost_UNREPORTED_not_zero():
    # Failing to read a cost must never look like a zero cost.
    body = WORKSTREAM.read_text(encoding="utf-8")
    assert "$laneCostReported = $false" in body, "cost reportedness does not default to false"


def test_the_refund_requires_all_three_conditions(tmp_path):
    rows = [_row('ZERO', 1, 0), _row('SUCCESS', 0, 0),
            _row('UNKNOWN', 1, 0, reported=False), _row('PAID', 1, 0.01)]
    assert _budget_of(tmp_path, rows) == 3


def test_the_refund_is_announced_rather_than_silent():
    # A budget that silently un-spends itself is indistinguishable from a miscount.
    assert "LOOP: refunded dispatch" in LOOP_SCRIPT.read_text(encoding="utf-8")


def _run_reservation_budget(tmp_path, rows):
    ledger = tmp_path / 'dispatch-reservations.jsonl'
    ledger.write_text('\n'.join(json.dumps(row) for row in rows) + '\n', encoding='utf-8')
    harness = tmp_path / 'run-budget.ps1'
    harness.write_text('''param($Source,$Ledger,$Board)
$ErrorActionPreference='Stop'
Set-StrictMode -Version Latest
$tokens=$null;$errors=$null
$ast=[Management.Automation.Language.Parser]::ParseFile($Source,[ref]$tokens,[ref]$errors)
if($errors.Count){throw 'source parse failed'}
$functions=@($ast.FindAll({param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Get-ReservationBudget'},$true))
if($functions.Count -ne 1){throw 'shipped budget function missing or ambiguous'}
$calls=@($ast.FindAll({param($n) $n -is [Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'Get-ReservationBudget'},$true))
if($calls.Count -ne 1){throw 'loop must call the shipped reducer'}
Invoke-Expression $functions[0].Extent.Text
$spent=Get-ReservationBudget -LedgerPath $Ledger -TodayUtc ([datetime]'2026-09-05T12:00:00Z') -BoardRoot $Board
Write-Output ('SPENT=' + $spent)
''', encoding='utf-8')
    result = subprocess.run(['pwsh', '-NoProfile', '-NonInteractive', '-File', str(harness),
        '-Source', str(LOOP_SCRIPT), '-Ledger', str(ledger), '-Board', str(tmp_path)], text=True, capture_output=True)
    assert result.returncode == 0, result.stdout + result.stderr
    return int(result.stdout.split('SPENT=')[-1].strip())


def _reservation_fixture(tmp_path, index=0, exit_code=1, cost=0.0, reported=True):
    # Disposable actual-schema evidence. These are fixtures, never live lane receipts.
    run = tmp_path / '.claude-state' / 'fleet-runs' / f'fixture-{index}'
    run.mkdir(parents=True, exist_ok=True)
    receipt_path = run / 'sonnet-001.receipt.json'
    receipt = {'schema': 'mlv-app/fleet-lane-receipt/v1', 'lane': 'sonnet', 'card': f'CARD-{index}',
        'startedUtc': '2026-09-05T09:00:01Z', 'endedUtc': '2026-09-05T09:00:02Z',
        'exitCode': exit_code, 'spend': {'costReported': reported, 'costUsd': cost},
        'promptPath': str(run / 'sonnet-001.prompt.txt'), 'outputPath': str(run / 'sonnet-001.last.txt')}
    receipt_path.write_text(json.dumps(receipt), encoding='utf-8')
    reserved = {'reservationId': f'ID-{index}', 'state': 'reserved', 'lane': 'sonnet', 'card': f'CARD-{index}',
        'runDir': str(run), 'recordedUtc': '2026-09-05T09:00:00Z'}
    terminal = {**reserved, 'state': 'refunded', 'recordedUtc': '2026-09-05T09:00:03Z',
        'receiptPath': str(receipt_path), 'receiptSha256': sha256_of(receipt_path),
        'laneExitCode': exit_code, 'laneCostReported': reported, 'laneCostUsd': cost}
    return reserved, terminal, receipt, receipt_path


def _budget_of(tmp_path, rows):
    # Exercise the production reservation reducer using the historical cases'
    # exit/cost facts, translated into the new receipt-bound ledger contract.
    ledger = []
    for index, row in enumerate(rows):
        reserved, terminal, _, _ = _reservation_fixture(tmp_path, index, row['laneExitCode'],
            row['laneCostUsd'], row['laneCostReported'])
        ledger.extend([reserved, terminal])
    return _run_reservation_budget(tmp_path, ledger)



def _row(card, exit_code, cost, reported=True):
    return {
        "cardId": card, "dispatchedUtc": "2026-09-05T03:49:26.0000000Z",
        "laneExitCode": exit_code, "laneCostUsd": cost, "laneCostReported": reported,
    }


def test_the_three_real_receipts_from_20260905_score_correctly(tmp_path):
    rows = [
        _row("GATE-FAMILY-BOOKED", 1, 0.0),        # 429 in 2.8s, bought nothing -> REFUND
        _row("CITE-TXN-1", 1, 2.244599),           # failed, but USD 2.24 is gone -> CHARGE
        _row("CLEANUP-1", 0, 2.048145),            # succeeded                    -> CHARGE
    ]
    assert _budget_of(tmp_path, rows) == 2


def test_a_failed_but_EXPENSIVE_lane_is_still_charged(tmp_path):
    assert _budget_of(tmp_path, [_row("X", 1, 2.24)]) == 1


def test_an_unreported_cost_is_never_treated_as_free(tmp_path):
    assert _budget_of(tmp_path, [_row("X", 1, None, reported=False)]) == 1


def test_a_successful_free_lane_is_still_charged(tmp_path):
    # exit 0 means work happened, whatever it cost.
    assert _budget_of(tmp_path, [_row("X", 0, 0.0)]) == 1


@pytest.mark.parametrize('mutation', [
    'charged', 'duplicate_terminal', 'duplicate_reserved', 'cross_day_terminal',
    'missing_receipt', 'wrong_hash', 'changed_receipt', 'foreign_lane', 'foreign_card',
    'foreign_prompt', 'foreign_output', 'missing_run', 'foreign_terminal_run',
    'bool_exit', 'string_cost', 'bool_cost', 'null_cost', 'string_reported',
    'receipt_before_reservation', 'receipt_after_terminal', 'copied_cost_mismatch',
])
def test_reservation_refund_rejects_ambiguous_or_unbound_evidence(tmp_path, mutation):
    reserved, terminal, receipt, path = _reservation_fixture(tmp_path)
    rows = [reserved, terminal]
    if mutation == 'charged': terminal['state'] = 'charged'
    elif mutation == 'duplicate_terminal': rows.append(dict(terminal))
    elif mutation == 'duplicate_reserved': rows.append(dict(reserved))
    elif mutation == 'cross_day_terminal': rows.append({**terminal, 'recordedUtc': '2026-09-06T01:00:00Z'})
    elif mutation == 'missing_receipt': path.unlink()
    elif mutation == 'wrong_hash': terminal['receiptSha256'] = '0' * 64
    elif mutation == 'changed_receipt': path.write_text('{}')
    elif mutation == 'foreign_lane': receipt['lane'] = 'opus'
    elif mutation == 'foreign_card': receipt['card'] = 'FOREIGN'
    elif mutation == 'foreign_prompt': receipt['promptPath'] = str(tmp_path / 'foreign.prompt.txt')
    elif mutation == 'foreign_output': receipt['outputPath'] = str(tmp_path / 'foreign.last.txt')
    elif mutation == 'missing_run': reserved.pop('runDir')
    elif mutation == 'foreign_terminal_run': terminal['runDir'] = str(tmp_path / 'foreign')
    elif mutation == 'bool_exit': receipt['exitCode'] = True
    elif mutation == 'string_cost': receipt['spend']['costUsd'] = '0'
    elif mutation == 'bool_cost': receipt['spend']['costUsd'] = False
    elif mutation == 'null_cost': receipt['spend']['costUsd'] = None
    elif mutation == 'string_reported': receipt['spend']['costReported'] = 'true'
    elif mutation == 'receipt_before_reservation': receipt['startedUtc'] = '2026-09-05T08:00:00Z'
    elif mutation == 'receipt_after_terminal': receipt['endedUtc'] = '2026-09-05T10:00:00Z'
    elif mutation == 'copied_cost_mismatch': terminal['laneCostUsd'] = 1
    if mutation.startswith(('foreign_lane', 'foreign_card', 'foreign_prompt', 'foreign_output',
                            'bool_', 'string_', 'null_', 'receipt_')):
        path.write_text(json.dumps(receipt), encoding='utf-8')
        terminal['receiptSha256'] = sha256_of(path)
    assert _run_reservation_budget(tmp_path, rows) == 1


def test_malformed_reservation_ids_each_count_without_sentinel_collision(tmp_path):
    reserved, _, _, _ = _reservation_fixture(tmp_path)
    rows = [{**reserved, 'reservationId': value} for value in (None, '', 23, '__malformed__0')]
    assert _run_reservation_budget(tmp_path, rows) == 4


def test_reservation_budget_preserves_utc_boundary_and_counts_unresolved_once(tmp_path):
    reserved, _, _, _ = _reservation_fixture(tmp_path)
    rows = [reserved, dict(reserved),
        {**reserved, 'reservationId': 'PREVIOUS', 'recordedUtc': '2026-09-04T23:59:59Z'},
        {**reserved, 'reservationId': 'OFFSET', 'recordedUtc': '2026-09-04T20:00:00-05:00'}]
    assert _run_reservation_budget(tmp_path, rows) == 2


@pytest.mark.parametrize('bad_row', [None, [], {'state': 'mystery', 'recordedUtc': '2026-09-05T09:00:00Z'},
    {'state': 'reserved', 'recordedUtc': 'not-a-date'}])
def test_malformed_ledger_cannot_create_budget(tmp_path, bad_row):
    with pytest.raises(AssertionError):
        _run_reservation_budget(tmp_path, [bad_row])


@pytest.mark.parametrize('exit_code,cost,reported,expected', [
    (1, 0, True, 'refunded'), (0, 0, True, 'charged'), (1, 2.24, True, 'charged'),
    (1, None, False, 'charged'), (1, '0', True, 'charged'), (1, False, True, 'charged'),
    (1, 0, 'true', 'charged'),
])
def test_dispatch_terminal_uses_actual_typed_receipt_bytes(tmp_path, exit_code, cost, reported, expected):
    reserved, _, _, path = _reservation_fixture(tmp_path, exit_code=exit_code, cost=cost, reported=reported)
    harness = tmp_path / 'terminal-writer.ps1'
    harness.write_text('''param($Source,$Board,$Run,$ExitCode)
$ErrorActionPreference='Stop'
Set-StrictMode -Version Latest
$RepoRoot=$Board
$ReservationsPath=Join-Path $Board 'writer-ledger.jsonl'
$tokens=$null;$errors=$null
$ast=[Management.Automation.Language.Parser]::ParseFile($Source,[ref]$tokens,[ref]$errors)
if($errors.Count){throw 'source parse failed'}
foreach($name in @('Get-DispatchSpendEvidence','Write-DispatchReservation')) {
    $found=@($ast.FindAll({param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $name},$true))
    if($found.Count -ne 1){throw 'writer function missing or ambiguous'}
    Invoke-Expression $found[0].Extent.Text
}
$row=Write-DispatchReservation -ReservationId 'TEST-ID' -State charged -Card 'CARD-0' -Kind product -Lane sonnet -RunDir $Run -ObservedExit ([int]$ExitCode)
$row|ConvertTo-Json -Depth 6 -Compress
''', encoding='utf-8')
    result = subprocess.run(['pwsh', '-NoProfile', '-NonInteractive', '-File', str(harness),
        '-Source', str(WORKSTREAM), '-Board', str(tmp_path), '-Run', reserved['runDir'],
        '-ExitCode', str(exit_code)], text=True, capture_output=True)
    assert result.returncode == 0, result.stdout + result.stderr
    terminal = json.loads(result.stdout.strip().splitlines()[-1])
    assert terminal['state'] == expected
    assert terminal['runDir'] == reserved['runDir']
    assert json.loads((tmp_path / 'writer-ledger.jsonl').read_text(encoding='utf-8-sig')) == terminal
    if expected == 'refunded':
        assert terminal['receiptSha256'] == sha256_of(path)
        assert (tmp_path / terminal['receiptPath']).resolve() == path.resolve()
        assert terminal['laneCostReported'] is True and terminal['laneCostUsd'] == 0


# --- TOOL-GUARD-COVERAGE-ARM-UNSATISFIABLE-1: COMPLETE coverage through the REAL reader. Plan 0.6
# ratified that unfreezing needs seven days of version-enforced all-venue accounting; before this,
# Read-DispatchEvidence returned PARTIAL on every path, so every GREEN test injected COMPLETE.
# These cases drive the actual guard against a disposable repo, ledger and receipt tree.

COVERAGE_WINDOW_START = RATIO_SOURCE_AS_OF - 7 * RATIO_SOURCE_DAY
COVERAGE_LANDED = RATIO_SOURCE_AS_OF - 20 * RATIO_SOURCE_DAY


def coverage_stamp(epoch):
    return datetime.fromtimestamp(epoch, timezone.utc).isoformat().replace("+00:00", "Z")


def coverage_repo(tmp_path, landed=True):
    tmp_path.mkdir(parents=True, exist_ok=True)
    root, _ = fixture_template(("coverage_repo", landed), lambda r: _build_coverage_repo(r, landed))
    repo = tmp_path / "repo"
    shutil.copytree(root / "repo", repo)
    return repo


def _build_coverage_repo(tmp_path, landed=True):
    """Share 6/10 over the window, two recognized product PRs, so only coverage and rate decide."""
    tmp_path.mkdir(parents=True, exist_ok=True)
    repo = ratio_source_init_repo(tmp_path / "repo")
    # A root commit outside the window, so every in-window landing has a first parent.
    ratio_source_commit(repo, "base", RATIO_SOURCE_AS_OF - 30 * RATIO_SOURCE_DAY, {"docs/base.txt": "base"})
    # The ledger writer "lands" on the source ref before the window; rows older than this commit never start the clock.
    if landed:
        ratio_source_commit(repo, "land ledger writer", COVERAGE_LANDED, {"tools/coordination/Invoke-Lane.ps1": "function Add-DispatchLedgerRow([string]$Path, $Row) { } # MLV-DISPATCH-LEDGER-WRITER-V3-SERIALIZED\n"})
    for index in range(10):
        if index < 6:
            subject, path = f"product change {index} (#{101 + index % 2})", f"src/p{index}.txt"
        else:
            subject, path = f"docs {index}", f"docs/d{index}.txt"
        ratio_source_commit(repo, subject, RATIO_SOURCE_AS_OF - RATIO_SOURCE_DAY + index, {path: str(index)})
    return repo


def coverage_receipt(fleet, name, epoch, *, text=None, schema="mlv-app/fleet-lane-receipt/v1"):
    path = fleet / "run" / name
    path.parent.mkdir(parents=True, exist_ok=True)
    if text is None:
        text = json.dumps({"schema": schema, "state": "complete", "lane": "sol", "startedUtc": coverage_stamp(epoch)})
    path.write_text(text, encoding="utf-8")
    os.utime(path, (epoch, epoch))
    return path


def coverage_row(epoch, state="reserved", receipt=None, version=2, **extra):
    row = {"state": state, "recordedUtc": coverage_stamp(epoch), "lane": "sol", "card": "C"}
    if version is not None:
        row["schemaVersion"] = version
    if receipt is not None:
        row["receiptPath"] = str(receipt)
    row.update(extra)
    return json.dumps(row)


def coverage_guard(repo, ledger, fleet):
    command = [
        "pwsh", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
        "-File", str(RATIO_SOURCE_GUARD), "-RepoRoot", str(repo), "-SourceRef", "master",
        "-AsOfEpoch", str(RATIO_SOURCE_AS_OF), "-ReservationsPath", str(ledger),
        "-LegacyDispatchPath", str(ledger.parent / "absent-legacy.jsonl"), "-FleetRunsPath", str(fleet),
    ]
    result = ratio_source_run(*command)
    assert result.returncode == 0, result.stdout + result.stderr
    return json.loads(result.stdout)


def coverage_enforced_fixture(tmp_path, landed=True):
    repo = coverage_repo(tmp_path, landed=landed)
    fleet = tmp_path / "fleet-runs"
    fleet.mkdir()
    first = coverage_receipt(fleet, "sol-001.receipt.json", RATIO_SOURCE_AS_OF - 3600)
    second = coverage_receipt(fleet, "sol-002.receipt.json", RATIO_SOURCE_AS_OF - 1800)
    rows = [
        # Enforcement began before the window: the first versioned row predates windowStart.
        coverage_row(COVERAGE_WINDOW_START - 60, state="charged"),
        coverage_row(RATIO_SOURCE_AS_OF - 3600, receipt=first),
        coverage_row(RATIO_SOURCE_AS_OF - 1800, state="linked", receipt=second, reservationId="R-1", venue="invoke-lane"),
        # The dispatcher reservation the linked row above names.
        coverage_row(RATIO_SOURCE_AS_OF - 1801, reservationId="R-1", venue="invoke-workstream"),
    ]
    return repo, fleet, rows, first, second


def test_ratio_coverage_complete_goes_green_through_the_real_reader(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert payload["dispatchCoverage"] == "COMPLETE", payload["reasons"]
    # The linked row names a receipt but is not a second launch.
    assert payload["dispatchesObserved"] == 2
    assert payload["recognizedProductPrIds"] == [101, 102]
    assert payload["verdict"] == "GREEN", (payload["reasons"], payload["productShare7d"], payload["dispatchesPerLandedProductPr7dLowerBound"])
    assert payload["reasons"] == []


def test_ratio_coverage_unreserved_invoke_lane_receipt_stays_red(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    coverage_receipt(fleet, "opus-001.receipt.json", RATIO_SOURCE_AS_OF - 900)
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert payload["dispatchCoverage"] == "PARTIAL"
    assert payload["verdict"] == "RED"
    assert "COVERAGE_RECEIPT_UNRESERVED" in payload["reasons"]


def test_ratio_coverage_window_that_starts_before_enforcement_stays_red(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows[1:]) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert payload["verdict"] == "RED"
    assert "COVERAGE_WINDOW_PREDATES_ENFORCEMENT" in payload["reasons"]


def test_ratio_coverage_unversioned_row_after_enforcement_stays_red(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows + [coverage_row(RATIO_SOURCE_AS_OF - 600, version=None)]) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert payload["verdict"] == "RED"
    assert "COVERAGE_UNVERSIONED_ROW_AFTER_ENFORCEMENT" in payload["reasons"]


def test_ratio_coverage_legacy_only_ledger_is_not_enforced_and_not_malformed(tmp_path):
    repo, fleet, _, _, _ = coverage_enforced_fixture(tmp_path)
    ledger = tmp_path / "ledger.jsonl"
    # Unversioned history, including an out-of-window row with no state, is legacy - never malformed.
    ledger.write_text("\n".join([
        coverage_row(COVERAGE_WINDOW_START - 999, version=None),
        json.dumps({"recordedUtc": coverage_stamp(COVERAGE_WINDOW_START - 998)}),
        coverage_row(RATIO_SOURCE_AS_OF - 10, version=None),
    ]) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert payload["malformedDispatchRows"] == 0
    assert payload["dispatchesObserved"] == 1
    assert "COVERAGE_NOT_ENFORCED" in payload["reasons"]
    assert payload["verdict"] == "RED"


def test_ratio_coverage_missing_receipt_unreadable_and_in_flight_are_never_complete(tmp_path):
    repo, fleet, rows, first, _ = coverage_enforced_fixture(tmp_path)
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    first.unlink()
    payload = coverage_guard(repo, ledger, fleet)
    assert "COVERAGE_RESERVATION_RECEIPT_MISSING" in payload["reasons"]
    assert payload["verdict"] == "RED"

    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path / "b")
    coverage_receipt(fleet, "luna-001.receipt.json", RATIO_SOURCE_AS_OF - 100, text="")
    coverage_receipt(fleet, "luna-002.receipt.json", RATIO_SOURCE_AS_OF - 100, text="{not json")
    coverage_receipt(fleet, "luna-003.receipt.json", RATIO_SOURCE_AS_OF - 100, text=json.dumps({
        "schema": "mlv-app/fleet-lane-receipt/v1", "state": "reserved", "reservedUtc": coverage_stamp(RATIO_SOURCE_AS_OF - 100)}))
    ledger = tmp_path / "b" / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert "COVERAGE_RECEIPT_IN_FLIGHT" in payload["reasons"]
    assert "COVERAGE_RECEIPT_UNREADABLE" in payload["reasons"]
    assert "COVERAGE_RECEIPT_UNRESERVED" not in payload["reasons"], "a bare slot marker is in flight, not unreserved"
    assert payload["dispatchCoverage"] == "PARTIAL"

    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path / "c")
    ledger = tmp_path / "c" / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, tmp_path / "c" / "no-such-fleet-runs")
    assert "COVERAGE_RECEIPTS_UNAVAILABLE" in payload["reasons"]
    assert payload["verdict"] == "RED"


def test_ratio_coverage_ignores_other_schemas_pre_window_receipts_and_refused_launches(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    coverage_receipt(fleet, "other.receipt.json", RATIO_SOURCE_AS_OF - 50, schema="mlv-app/something-else/v1")
    coverage_receipt(fleet, "old.receipt.json", COVERAGE_WINDOW_START - 50)
    coverage_receipt(fleet, "refused.receipt.json", RATIO_SOURCE_AS_OF - 40, text=json.dumps({
        "schema": "mlv-app/fleet-lane-receipt/v1", "state": "failed", "startedUtc": coverage_stamp(RATIO_SOURCE_AS_OF - 40),
        "failure": "dispatch-ledger-write-failed: disk full"}))
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert payload["dispatchCoverage"] == "COMPLETE", payload["reasons"]
    assert payload["verdict"] == "GREEN"


def test_ratio_coverage_every_launch_venue_writes_a_versioned_ledger_row():
    lane = LANE_RUNNER.read_text(encoding="utf-8")
    ws = RATIO_WORKSTREAM.read_text(encoding="utf-8")
    # Invoke-Lane: the row names the receipt slot, is written before any provider starts, and a
    # failed write refuses the launch.
    slot = lane.index("[System.IO.FileMode]::CreateNew")
    row = lane.index("Add-DispatchLedgerRow -Path $DispatchLedgerPath")
    start = lane.index("[Diagnostics.Process]::Start($psi)")
    assert slot < row < start
    assert "throw \"dispatch-ledger-write-failed:" in lane
    assert "schemaVersion = 2" in lane and "receiptPath   = $rcptPath" in lane
    assert "[void]$psi.Environment.Remove('MLV_DISPATCH_RESERVATION_ID')" in lane
    # Invoke-Workstream: versioned rows, and the reservation id is handed to BOTH launch sites
    # (Invoke-Lane directly and Start-EditingLane) before launch and cleared after.
    assert "schemaVersion = 2" in ws and "venue         = 'invoke-workstream'" in ws
    assert ws.count("$env:MLV_DISPATCH_RESERVATION_ID = $reservationId") == 2
    assert ws.count("Remove-Item Env:\\MLV_DISPATCH_RESERVATION_ID") == 2
    for launch in ("-File $LaneRunner", "-File $StartEditingLane"):
        at = ws.index(launch)
        assert ws.rindex("$env:MLV_DISPATCH_RESERVATION_ID = $reservationId", 0, at) > ws.rindex("-State 'reserved'", 0, at)


# --- PR #127 round 2 (sol CHANGES_REQUESTED at 7e41d5b8): four ways COMPLETE could be reached without
# seven days of all-venue accounting. Each case must stay RED.

def test_ratio_coverage_rows_from_an_unlanded_writer_never_start_the_clock(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path, landed=False)
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert payload["verdict"] == "RED"
    assert "COVERAGE_NOT_ENFORCED" in payload["reasons"]


def test_ratio_coverage_rows_older_than_the_landing_commit_never_start_the_clock(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    ledger = tmp_path / "ledger.jsonl"
    # The only row that predates the window was written before the writer landed.
    rows[0] = coverage_row(COVERAGE_LANDED - 60, state="charged")
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert "COVERAGE_WINDOW_PREDATES_ENFORCEMENT" in payload["reasons"], payload["reasons"]
    assert payload["verdict"] == "RED"


def test_ratio_coverage_unmatched_or_duplicate_links_count_as_launches(tmp_path):
    repo, fleet, rows, _, second = coverage_enforced_fixture(tmp_path)
    ledger = tmp_path / "ledger.jsonl"
    extra = [
        coverage_row(RATIO_SOURCE_AS_OF - 1700, state="linked", receipt=second, reservationId="R-1", venue="invoke-lane"),
        coverage_row(RATIO_SOURCE_AS_OF - 1600, state="linked", reservationId="NO-SUCH-RESERVATION", venue="invoke-lane"),
    ]
    ledger.write_text("\n".join(rows + extra) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert payload["dispatchesObserved"] == 4, "a duplicate and an unmatched link are each a launch"
    assert "COVERAGE_LINK_UNMATCHED" in payload["reasons"]
    assert payload["verdict"] == "RED"


def test_ratio_coverage_a_receipt_with_an_old_file_time_is_still_judged_by_startedUtc(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    stale = coverage_receipt(fleet, "opus-009.receipt.json", RATIO_SOURCE_AS_OF - 500)
    os.utime(stale, (COVERAGE_WINDOW_START - 9999, COVERAGE_WINDOW_START - 9999))
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert "COVERAGE_RECEIPT_UNRESERVED" in payload["reasons"]
    assert payload["verdict"] == "RED"


def test_ratio_coverage_a_stale_worktree_runner_keeping_receipts_in_its_worktree_is_seen(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    worktree = tmp_path / "wt"
    ratio_source_git(repo, "worktree", "add", "-q", str(worktree))
    coverage_receipt(worktree / ".claude-state" / "fleet-runs", "sonnet-001.receipt.json", RATIO_SOURCE_AS_OF - 300)
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert "COVERAGE_RECEIPT_UNRESERVED" in payload["reasons"], payload["reasons"]
    assert payload["verdict"] == "RED"


# --- PR #127 round 3 (sol CHANGES_REQUESTED at 84ad327b).

def test_ratio_coverage_a_registered_checkout_with_a_stale_runner_is_never_complete(tmp_path):
    # -RunDir can point anywhere, so a stale runner's receipt may never be scanned; the runner itself is.
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    worktree = tmp_path / "old"
    ratio_source_git(repo, "worktree", "add", "-q", str(worktree))
    (worktree / "tools" / "coordination" / "Invoke-Lane.ps1").write_text("# a runner from before the ledger writer\n", encoding="utf-8")
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert "COVERAGE_STALE_RUNNER_PRESENT" in payload["reasons"], payload["reasons"]
    assert payload["verdict"] == "RED"


def test_ratio_coverage_a_runner_replaced_inside_the_window_is_never_complete(tmp_path):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    runner = repo / "tools" / "coordination" / "Invoke-Lane.ps1"
    os.utime(runner, (RATIO_SOURCE_AS_OF - 3600, RATIO_SOURCE_AS_OF - 3600))
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert "COVERAGE_RUNNER_UPDATED_IN_WINDOW" in payload["reasons"], payload["reasons"]
    assert payload["verdict"] == "RED"


def test_ratio_ledger_writers_in_both_launchers_never_lose_a_row_under_contention(tmp_path):
    # FileMode.Append snapshots EOF per stream, so unserialized concurrent appends can overwrite rows.
    # Both writers must take the same machine-wide mutex: 4 processes x 40 rows, mixed writers.
    ledger = tmp_path / "ledger.jsonl"
    harness = tmp_path / "writer.ps1"
    harness.write_text('''param($Lane,$Workstream,$Ledger,$Which,$Count)
$ErrorActionPreference='Stop'
Set-StrictMode -Version Latest
$ReservationsPath=$Ledger
$tokens=$null;$errors=$null
foreach($pair in @(@($Lane,'Add-DispatchLedgerRow'),@($Workstream,'Write-DispatchReservation'))) {
    $ast=[Management.Automation.Language.Parser]::ParseFile($pair[0],[ref]$tokens,[ref]$errors)
    if($errors.Count){throw 'source parse failed'}
    $found=@($ast.FindAll({param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $pair[1]},$true))
    if($found.Count -ne 1){throw "missing $($pair[1])"}
    Invoke-Expression $found[0].Extent.Text
}
for($i=0;$i -lt [int]$Count;$i++){
    if($Which -eq 'lane'){ Add-DispatchLedgerRow -Path $Ledger -Row ([ordered]@{schemaVersion=2;state='reserved';n=$i;pad=('x'*512);recordedUtc=(Get-Date).ToUniversalTime().ToString('o')}) }
    else { $null = Write-DispatchReservation -ReservationId "W-$PID-$i" -State reserved -Card C -Kind product -Lane sonnet -RunDir R }
}
''', encoding="utf-8")
    procs = [
        subprocess.Popen(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness), "-Lane", str(LANE_RUNNER),
                          "-Workstream", str(RATIO_WORKSTREAM), "-Ledger", str(ledger), "-Which", which, "-Count", "40"],
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        for which in ("lane", "workstream", "lane", "workstream")
    ]
    for proc in procs:
        out, err = proc.communicate(timeout=300)
        assert proc.returncode == 0, out + err
    lines = [line for line in ledger.read_text(encoding="utf-8-sig").splitlines() if line.strip()]
    assert len(lines) == 160
    for line in lines:
        json.loads(line)


def test_loop_budget_ignores_invoke_lane_ledger_rows_and_never_halts_on_linked(tmp_path):
    # PR #127: Invoke-Lane now writes 'reserved' (direct) and 'linked' rows for the ratio guard's
    # coverage. Before the fix, 'linked' threw 'unknown reservation state' in the loop's reducer,
    # halting every cycle, and direct hub/review launches would have spent the unattended budget.
    rows = [
        {'reservationId': 'W-1', 'state': 'reserved', 'schemaVersion': 2, 'venue': 'invoke-workstream',
         'lane': 'sonnet', 'card': 'C', 'runDir': 'R', 'recordedUtc': '2026-09-05T09:00:00Z'},
        {'reservationId': 'W-1', 'state': 'linked', 'schemaVersion': 2, 'venue': 'invoke-lane',
         'lane': 'sonnet', 'card': 'C', 'runDir': 'R', 'receiptPath': 'R/sonnet-001.receipt.json', 'recordedUtc': '2026-09-05T09:00:01Z'},
        {'reservationId': 'L-1', 'state': 'reserved', 'schemaVersion': 2, 'venue': 'invoke-lane',
         'lane': 'sol', 'card': 'REVIEW', 'runDir': 'R2', 'receiptPath': 'R2/sol-001.receipt.json', 'recordedUtc': '2026-09-05T10:00:00Z'},
    ]
    assert _run_reservation_budget(tmp_path, rows) == 1


@pytest.mark.parametrize("writer,text", [
    # The unserialized round-2 runner already had the writer function but no mutex (sol, PR #127 r3).
    ("Invoke-Lane.ps1", "function Add-DispatchLedgerRow([string]$Path, $Row) { [IO.File]::Open($Path, 'Append') }\n"),
    ("Invoke-Workstream.ps1", "function Write-DispatchReservation { Add-Content -LiteralPath $ReservationsPath -Value $row }\n"),
])
def test_ratio_coverage_a_writer_without_the_serialized_marker_is_stale_even_with_an_old_file_time(tmp_path, writer, text):
    repo, fleet, rows, _, _ = coverage_enforced_fixture(tmp_path)
    worktree = tmp_path / "unsafe"
    ratio_source_git(repo, "worktree", "add", "-q", str(worktree))
    target = worktree / "tools" / "coordination" / writer
    target.write_text(text, encoding="utf-8")
    os.utime(target, (COVERAGE_WINDOW_START - 9999, COVERAGE_WINDOW_START - 9999))
    ledger = tmp_path / "ledger.jsonl"
    ledger.write_text("\n".join(rows) + "\n", encoding="utf-8")
    payload = coverage_guard(repo, ledger, fleet)
    assert "COVERAGE_STALE_RUNNER_PRESENT" in payload["reasons"], payload["reasons"]
    assert payload["verdict"] == "RED"


def test_ratio_coverage_marker_is_carried_by_both_shipped_writers_and_the_guard():
    marker = "MLV-DISPATCH-LEDGER-WRITER-V3-SERIALIZED"
    for path in (LANE_RUNNER, RATIO_WORKSTREAM, RATIO_SOURCE_GUARD):
        assert marker in path.read_text(encoding="utf-8"), path


# ---------------------------------------------------------------- HOST-FSMONITOR-DAEMON-LEAK-1
# MEASURED 2026-10-17 on Virtual-Ten: 65 `git fsmonitor--daemon run --detach` processes for 64 worktrees, the oldest 17 h old,
# ~51 MiB private each, host commit 61 GiB against a 60 GiB gate. The board's .git/config carries core.fsmonitor=true, every
# linked worktree inherits it, the first `git status` in a worktree starts a daemon, and nothing stopped it when the lane ended.
# (a) lane worktrees get a worktree-scoped core.fsmonitor=false at creation / launch; (b) retirement stops the daemon first.
FSMON_LIB = ROOT / "tools" / "coordination" / "lane-fsmonitor.ps1"
FSMON_PWSH = shutil.which("pwsh")
fsmon_only = pytest.mark.skipif(
    sys.platform != "win32" or FSMON_PWSH is None,
    reason="the builtin fsmonitor daemon and the PowerShell helpers are exercised on the Windows venue only",
)


def fsmon_pwsh(body):
    return subprocess.run(
        [FSMON_PWSH, "-NoProfile", "-NonInteractive", "-Command", f". '{FSMON_LIB}'; {body}"],
        text=True, capture_output=True,
    )


def fsmon_watching(path):
    done = subprocess.run(["git", "-C", str(path), "fsmonitor--daemon", "status"], text=True, capture_output=True)
    return "is watching" in (done.stdout + done.stderr)


@pytest.fixture
def fsmon_board(tmp_path):
    """A board with core.fsmonitor=true at repo scope (the live shape) and one linked lane worktree. Stops any daemon on exit."""
    main = tmp_path / "board"
    main.mkdir()
    make_repo(main)
    git(main, "config", "core.fsmonitor", "true")
    wt = tmp_path / "lane-wt"
    # -c core.fsmonitor=false: the fixture itself must not start the daemon it is about to measure.
    git(main, "-c", "core.fsmonitor=false", "worktree", "add", "-q", "-b", "lane", str(wt))
    try:
        yield main, wt
    finally:
        for p in (wt, main):
            subprocess.run(["git", "-C", str(p), "fsmonitor--daemon", "stop"], capture_output=True)


@fsmon_only
def test_fsmonitor_disable_is_worktree_scoped_and_a_status_then_starts_no_daemon(fsmon_board):
    main, wt = fsmon_board
    git(main, "config", "extensions.worktreeConfig", "true")
    done = fsmon_pwsh(f"(Disable-LaneWorktreeFsmonitor -WorkDir '{wt}').action")
    assert done.returncode == 0 and done.stdout.strip() == "disabled", (done.stdout, done.stderr)
    assert git(wt, "config", "--get", "core.fsmonitor") == "false"
    assert git(main, "config", "--local", "--get", "core.fsmonitor") == "true", "the board's own setting must be untouched"
    git(wt, "status", "--porcelain")
    assert not fsmon_watching(wt), "a status in the disabled worktree started a daemon"


@fsmon_only
def test_fsmonitor_control_a_status_in_an_untouched_worktree_does_start_a_daemon(fsmon_board):
    """The control: same fixture, no helper call. Proves the daemon the fix prevents is real, not an artifact."""
    main, wt = fsmon_board
    git(main, "config", "extensions.worktreeConfig", "true")
    git(wt, "status", "--porcelain")
    assert fsmon_watching(wt)


@fsmon_only
def test_fsmonitor_disable_refuses_to_write_the_shared_config_without_the_worktree_extension(fsmon_board):
    main, wt = fsmon_board
    done = fsmon_pwsh(f"(Disable-LaneWorktreeFsmonitor -WorkDir '{wt}') | ConvertTo-Json -Compress")
    assert done.returncode == 0, done.stderr
    assert '"action":"skipped"' in done.stdout and "extensions.worktreeConfig" in done.stdout, done.stdout
    assert git(main, "config", "--local", "--get", "core.fsmonitor") == "true"
    assert git(wt, "config", "--get", "core.fsmonitor") == "true", "without the extension nothing may be written"


@fsmon_only
def test_fsmonitor_helpers_never_touch_the_main_checkout(fsmon_board):
    main, wt = fsmon_board
    git(main, "config", "extensions.worktreeConfig", "true")
    git(main, "status", "--porcelain")  # starts the board's own daemon
    assert fsmon_watching(main)
    done = fsmon_pwsh(f"(Disable-LaneWorktreeFsmonitor -WorkDir '{main}').action; (Stop-LaneWorktreeFsmonitor -WorkDir '{main}').action")
    assert done.returncode == 0 and done.stdout.split() == ["skipped", "skipped"], (done.stdout, done.stderr)
    assert fsmon_watching(main), "the canonical board checkout's daemon was stopped"
    assert git(main, "config", "--local", "--get", "core.fsmonitor") == "true"


@fsmon_only
def test_fsmonitor_stop_ends_only_the_named_worktrees_daemon(fsmon_board):
    main, wt = fsmon_board
    git(main, "config", "extensions.worktreeConfig", "true")
    git(wt, "status", "--porcelain")
    git(main, "status", "--porcelain")
    assert fsmon_watching(wt) and fsmon_watching(main)
    done = fsmon_pwsh(f"(Stop-LaneWorktreeFsmonitor -WorkDir '{wt}').action")
    assert done.returncode == 0 and done.stdout.strip() == "stopped", (done.stdout, done.stderr)
    assert not fsmon_watching(wt)
    assert fsmon_watching(main)
    again = fsmon_pwsh(f"(Stop-LaneWorktreeFsmonitor -WorkDir '{wt}').action")
    assert again.stdout.strip() == "none", "a worktree with no daemon is a quiet no-op"


def test_fsmonitor_fix_is_wired_into_every_lane_worktree_path():
    coord = ROOT / "tools" / "coordination"
    retire = (coord / "Retire-LaneWorktree.ps1").read_text(encoding="utf-8")
    assert "lane-fsmonitor.ps1" in retire, "Retire-LaneWorktree.ps1 must load the helpers it calls"
    body = retire[retire.index("function Invoke-RetireLaneWorktree"):]
    # (b) the daemon is stopped before the worktree is removed, and (a) the worktree is switched off before the gate's first status.
    assert body.index("Disable-LaneWorktreeFsmonitor") < body.index("'status', '--porcelain', '-uall'")
    assert body.index("Stop-LaneWorktreeFsmonitor") < body.index("'worktree', 'remove'")
    for name in ("Invoke-Lane.ps1", "Invoke-Workstream.ps1", "Invoke-WorkstreamLoop.ps1"):
        assert "Disable-LaneWorktreeFsmonitor" in (coord / name).read_text(encoding="utf-8"), name
    # Every tracked `worktree add` also passes -c core.fsmonitor=false: the checkout inside `add` is itself a daemon starter.
    for name in ("Invoke-Workstream.ps1", "Invoke-WorkstreamLoop.ps1"):
        adds = [ln for ln in (coord / name).read_text(encoding="utf-8").splitlines() if "worktree add" in ln and ln.lstrip().startswith("&")]
        assert adds and all("core.fsmonitor=false" in ln for ln in adds), (name, adds)


# ---- r2 (sol r1 BLOCKER on d754de31): ORDER. The disable has to precede the first git command that reads the worktree's index; a disable that
# runs after the first `git status` leaves the daemon that status started. r1 pinned only that the call APPEARS in each script.
def test_fsmonitor_disable_precedes_the_first_git_command_in_invoke_lane():
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    disable = lane.index("$null = Disable-LaneWorktreeFsmonitor -WorkDir $WorkDir")
    first_git = re.search(r"^\$\w+\s*=\s*Invoke-GitCaptureUtf8\b", lane, re.M)
    assert first_git, "Invoke-Lane.ps1 no longer calls git at top level; re-pin this test on its first git command"
    assert disable < first_git.start(), "Invoke-Lane.ps1 runs git in the lane worktree before disabling its fsmonitor"
    assert "Stop-LaneWorktreeFsmonitor -WorkDir $WorkDir" in lane[disable:first_git.start()], "a relaunched worktree's running daemon must be stopped too"


def test_fsmonitor_protect_precedes_every_git_command_on_the_reused_continuation_worktree():
    ws = (ROOT / "tools" / "coordination" / "Invoke-Workstream.ps1").read_text(encoding="utf-8")
    protect = ws.index("$null = Protect-LaneWorktreeFsmonitor -WorkDir $existingWt")
    reuse_git = [m.start() for m in re.finditer(r"git -C \$existingWt\b", ws)]
    assert reuse_git, "the reuse path no longer runs git in $existingWt; re-pin this test"
    assert protect < min(reuse_git), "Invoke-Workstream.ps1 runs git in a reused worktree before protecting it"
    assert protect < ws.index("continuation-worktree-dirty"), "the dirty-worktree refusal (exit 6) must not be reachable before the protect"


def test_fsmonitor_disable_and_stop_precede_the_driver_worktree_reset():
    loop = (ROOT / "tools" / "coordination" / "Invoke-WorkstreamLoop.ps1").read_text(encoding="utf-8")
    sync = loop[loop.index("function Sync-DriverWorktree"):]
    created = sync.index("            return $null\n        }\n")  # end of the create-a-new-driver branch; what follows is the reuse path
    assert "Disable-DriverFsmonitor" in sync[created:sync.index("git -C $DriverRoot reset")], "the reused driver worktree is reset before its fsmonitor is disabled"
    helper = loop[loop.index("function Disable-DriverFsmonitor"):loop.index("function Sync-DriverWorktree")]
    assert "Disable-LaneWorktreeFsmonitor" in helper and "Stop-LaneWorktreeFsmonitor" in helper


@fsmon_only
def test_fsmonitor_protect_disables_and_stops_a_daemon_already_running(fsmon_board):
    main, wt = fsmon_board
    git(main, "config", "extensions.worktreeConfig", "true")
    git(wt, "status", "--porcelain")
    assert fsmon_watching(wt)
    done = fsmon_pwsh(f"$p = Protect-LaneWorktreeFsmonitor -WorkDir '{wt}'; $p.disable; $p.stop")
    assert done.returncode == 0 and done.stdout.split() == ["disabled", "stopped"], (done.stdout, done.stderr)
    assert not fsmon_watching(wt)
    git(wt, "status", "--porcelain")
    assert not fsmon_watching(wt), "a status after the protect started a daemon again"


def fsmon_continuation_board(tmp_path, monkeypatch, card_id, dirty, prestart):
    """A board with core.fsmonitor=true at repo scope and extensions.worktreeConfig on (the live shape), and a continuation branch checked out
    in an EXISTING worktree that predates the fix (no worktree-scoped override). prestart=True also leaves a daemon already running there."""
    dual, head = editing_board(tmp_path)
    git(tmp_path, "config", "extensions.worktreeConfig", "true")
    branch = "product/" + card_id
    git(tmp_path, "checkout", "-q", "-b", branch)
    (tmp_path / "stage1.txt").write_text("stage one\n")
    git(tmp_path, "add", "stage1.txt")
    git(tmp_path, "commit", "-qm", "stage one")
    tip = git(tmp_path, "rev-parse", "HEAD")
    git(tmp_path, "checkout", "-q", "--detach", head)
    wt = tmp_path / ("wt-" + card_id.lower())
    git(tmp_path, "-c", "core.fsmonitor=false", "worktree", "add", "-q", str(wt), branch)
    git(tmp_path, "config", "core.fsmonitor", "true")
    if dirty:
        (wt / "someone-elses-work.txt").write_text("uncommitted\n")
    if prestart:
        git(wt, "status", "--porcelain")
        assert fsmon_watching(wt), "the fixture failed to start the daemon it is about to measure"
    # The lane shim records the daemon state at the moment the lane would start, before the dispatcher's own cleanup can retire the worktree.
    probe = tmp_path / "fsmon-at-lane-start.txt"
    monkeypatch.setenv("MLV_FSMON_PROBE_OUT", str(probe))
    (dual / "Start-EditingLane.ps1").write_text(
        "param([string]$Lane,[string]$PromptFile,[string]$WorkDir,[string]$Card,[string]$RunDir,[string]$ExtraReadDir,[int]$TimeoutSec)\n"
        "$o = (& git -C $WorkDir fsmonitor--daemon status 2>&1 | Out-String)\n"
        "Set-Content -LiteralPath $env:MLV_FSMON_PROBE_OUT -Value ('PROBE ' + $o)\n"
        "exit 0\n", encoding="ascii")
    return dual, wt, tip, probe


def fsmon_continuation_cleanup(tmp_path, wt, card_id):
    for p in (wt, tmp_path):
        subprocess.run(["git", "-C", str(p), "fsmonitor--daemon", "stop"], capture_output=True)
    subprocess.run(["git", "worktree", "remove", "--force", str(wt)], cwd=tmp_path, check=False, capture_output=True)
    cleanup_lane_worktree(tmp_path, card_id)


@fsmon_only
@pytest.mark.parametrize("prestart", [False, True], ids=["no-daemon-yet", "daemon-already-running"])
@pytest.mark.parametrize("dirty", [False, True], ids=["clean", "dirty-exit6"])
def test_continuation_reuse_starts_and_leaves_no_fsmonitor_daemon(tmp_path, monkeypatch, dirty, prestart):
    """sol r1 BLOCKER: the reused-continuation path ran `git status` before disabling fsmonitor, so a worktree that predates the fix got a daemon
    on the dispatcher's own status; the dirty branch exits 6 before the later disable and never reached it at all."""
    card_id = "TEST-FSMON-CONT-%s-%s" % ("D" if dirty else "C", "P" if prestart else "N")
    dual, wt, tip, probe = fsmon_continuation_board(tmp_path, monkeypatch, card_id, dirty, prestart)
    try:
        result = run_editing_dispatch(tmp_path, [_reuse_card(dual, card_id)], card_id, extra=("-ContinueFromSha", tip), dry_run=False)
        if dirty:
            assert result.returncode == 6 and "REFUSED continuation-worktree-dirty" in result.stdout, result.stdout + result.stderr
            assert not fsmon_watching(wt), "the dirty-refusal path left a fsmonitor daemon running in the reused worktree"
            assert git(wt, "config", "--get", "core.fsmonitor") == "false"
        else:
            assert result.returncode == 0 and "reusing-worktree=" in result.stdout, result.stdout + result.stderr
            assert probe.exists(), "the lane shim never ran: " + result.stdout + result.stderr
            seen = probe.read_text(encoding="utf-8")
            assert "is watching" not in seen, "a fsmonitor daemon was running in the reused worktree when the lane started: " + seen
    finally:
        fsmon_continuation_cleanup(tmp_path, wt, card_id)


# ---------------------------------------------------------------- LANE-FSMONITOR-PIN-AND-RETIRE-HARDENING-1
# Two hardening findings left open by the #485 review.
# RETIRE-KEPT-WORKTREE-DAEMON-1: a worktree the retirement gate KEEPS (dirty, unpushed, held by a live process, ...) can hold a daemon that was
# already running before the fix landed; the daemon was stopped only on the remove path. It has to be stopped on every path that keeps it.
FSMON_RETIRE_LIB = ROOT / "tools" / "coordination" / "Retire-LaneWorktree.ps1"
FSMON_NO_PROCS = "[pscustomobject]@{ Procs = @(); SelfPids = @($PID) }"


def fsmon_retire(wt, snapshot=FSMON_NO_PROCS):
    script = (
        "$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest; "
        f". '{FSMON_RETIRE_LIB}'; $snap = {snapshot}; "
        f"Invoke-RetireLaneWorktree -WorkDir '{wt}' -MergeTarget 'master' -ProcessSnapshot $snap | ConvertTo-Json -Depth 4"
    )
    done = subprocess.run([FSMON_PWSH, "-NoProfile", "-NonInteractive", "-Command", script], text=True, capture_output=True)
    assert done.returncode == 0, (done.stdout, done.stderr)
    return json.loads(done.stdout)


@fsmon_only
@pytest.mark.parametrize(
    "extension,kept_reason,snapshot_for",
    [
        (True, "dirty", None),
        (True, "unpushed", None),
        (True, "live-process", lambda wt: "[pscustomobject]@{ Procs = @([pscustomobject]@{ ProcessId = 999999; Name = 'fake-editor.exe'; "
                                          f"CommandLine = 'fake-editor.exe --open {wt}' }}); SelfPids = @($PID) }}"),
        (False, "unpushed", None),
    ],
    ids=["dirty", "unpushed", "live-process", "unpushed-without-worktree-extension"],
)
def test_retire_stops_a_daemon_already_running_in_a_worktree_it_keeps(fsmon_board, extension, kept_reason, snapshot_for):
    """The fixture leaves a daemon running (a worktree that predates the fix). The fixture board has no remote, so any HEAD is `unpushed`. Without
    extensions.worktreeConfig the disable is skipped, so the gate's own status starts the daemon again: that case needs a stop at the end."""
    main, wt = fsmon_board
    if extension:
        git(main, "config", "extensions.worktreeConfig", "true")
    if kept_reason == "dirty":
        (wt / "someone-elses-work.txt").write_text("uncommitted\n")
    git(wt, "status", "--porcelain")
    assert fsmon_watching(wt), "the fixture failed to start the daemon it is about to measure"
    d = fsmon_retire(wt, snapshot_for(wt) if snapshot_for else FSMON_NO_PROCS)
    assert d["action"] == "kept" and d["reason"].startswith(kept_reason), d
    assert wt.exists()
    assert not fsmon_watching(wt), "a worktree the retirement gate kept still has its fsmonitor daemon: " + str(d["reason"])


@fsmon_only
@pytest.mark.parametrize("extension", [True, False], ids=["disable-took", "disable-skipped"])
def test_retire_records_each_fsmonitor_step_and_gates_the_final_stop_on_the_disable(fsmon_board, extension):
    """FSMONITOR-STOP-RESULT-VISIBILITY-1 (H1): the disposition carries what the disable and each stop did instead of discarding it.
    RETIRE-FSMONITOR-STOP-COST-1 (H2): the finally stop repeats the early one only when the disable did not take."""
    main, wt = fsmon_board
    if extension:
        git(main, "config", "extensions.worktreeConfig", "true")
    (wt / "someone-elses-work.txt").write_text("uncommitted\n")
    git(wt, "status", "--porcelain")
    assert fsmon_watching(wt), "the fixture failed to start the daemon it is about to measure"
    d = fsmon_retire(wt)
    assert d["action"] == "kept" and d["reason"].startswith("dirty"), d
    step = d["fsmonitorStop"]
    assert set(step) == {"disable", "early", "remove", "final"}, step
    assert step["early"] == "stopped", step
    assert step["remove"] is None, "a kept worktree never reaches the removal stop"
    if extension:
        assert step["disable"] == "disabled" and step["final"] == "not-run: disable succeeded", step
    else:
        assert step["disable"].startswith("skipped: extensions.worktreeConfig"), step
        assert step["final"] == "stopped", "the gate's own status restarted the daemon, so the final stop has to run and say so: " + str(step)
    assert not fsmon_watching(wt)


FSMON_STUB_DISABLE_TOOK = (
    "function Disable-LaneWorktreeFsmonitor { param($WorkDir) [pscustomobject]@{ action = 'disabled'; reason = $null } }"
)


def fsmon_retire_with_stopped_daemon_stub(wt, stop_outcomes):
    """Run the real Invoke-RetireLaneWorktree with the fsmonitor helpers replaced AFTER the library loads: the disable always takes, and the Nth
    stop call returns stop_outcomes[N-1] (the last repeats). Returns (disposition, number of stop calls). No daemon is involved, so the failed-stop
    path that cannot be provoked with a real daemon becomes deterministic."""
    outcomes = ",".join("'%s'" % o for o in stop_outcomes)
    stubs = (
        FSMON_STUB_DISABLE_TOOK + "; $global:StopCalls = 0; $global:Outcomes = @(" + outcomes + "); "
        "function Stop-LaneWorktreeFsmonitor { param($WorkDir) $i = [math]::Min($global:StopCalls, $global:Outcomes.Count - 1); $global:StopCalls++; "
        "if ($global:Outcomes[$i] -eq 'failed') { [pscustomobject]@{ action = 'failed'; reason = 'fsmonitor--daemon stop failed: stub' } } "
        "else { [pscustomobject]@{ action = $global:Outcomes[$i]; reason = $null } } }"
    )
    script = (
        "$ErrorActionPreference='Stop'; Set-StrictMode -Version Latest; "
        f". '{FSMON_RETIRE_LIB}'; {stubs}; $snap = {FSMON_NO_PROCS}; "
        f"$d = Invoke-RetireLaneWorktree -WorkDir '{wt}' -MergeTarget 'master' -ProcessSnapshot $snap; "
        "[pscustomobject]@{ d = $d; stopCalls = $global:StopCalls } | ConvertTo-Json -Depth 6"
    )
    done = subprocess.run([FSMON_PWSH, "-NoProfile", "-NonInteractive", "-Command", script], text=True, capture_output=True)
    assert done.returncode == 0, (done.stdout, done.stderr)
    out = json.loads(done.stdout)
    return out["d"], out["stopCalls"]


@fsmon_only
def test_retire_retries_a_failed_early_stop_once_when_the_disable_took(fsmon_board):
    """LANE-FSMONITOR-FOLLOWUPS-1 (b): the early stop failed (a daemon may still run) but the disable took, so the finally block used to write
    'not-run: disable succeeded' and never tried again. The disable only prevents a NEW daemon; it does not end one that is already running."""
    main, wt = fsmon_board
    (wt / "someone-elses-work.txt").write_text("uncommitted\n")
    d, calls = fsmon_retire_with_stopped_daemon_stub(wt, ["failed", "stopped"])
    assert d["action"] == "kept" and d["reason"].startswith("dirty"), "the retry must not change the disposition: " + str(d)
    step = d["fsmonitorStop"]
    assert step["disable"] == "disabled" and step["early"].startswith("failed:"), step
    assert step["final"] == "stopped", "a failed early stop after a successful disable must be retried and the retry recorded: " + str(step)
    assert calls == 2, "exactly one retry"


@fsmon_only
def test_retire_retry_of_a_failed_early_stop_is_bounded_and_records_its_failure(fsmon_board):
    main, wt = fsmon_board
    (wt / "someone-elses-work.txt").write_text("uncommitted\n")
    d, calls = fsmon_retire_with_stopped_daemon_stub(wt, ["failed"])
    assert d["action"] == "kept" and d["reason"].startswith("dirty"), d
    step = d["fsmonitorStop"]
    assert step["early"].startswith("failed:") and step["final"].startswith("failed:"), step
    assert calls == 2, "one retry, never a loop"


@fsmon_only
def test_retire_does_not_retry_when_the_early_stop_did_not_fail(fsmon_board):
    main, wt = fsmon_board
    (wt / "someone-elses-work.txt").write_text("uncommitted\n")
    d, calls = fsmon_retire_with_stopped_daemon_stub(wt, ["stopped"])
    step = d["fsmonitorStop"]
    assert step["early"] == "stopped" and step["final"] == "not-run: disable succeeded", step
    assert calls == 1


def test_fsmonitor_retire_never_discards_a_stop_result_and_gates_the_finally_stop():
    """Source pin for the paths the fixture cannot reach hermetically (a real retirement depends on the host's live processes): the removal stop is
    recorded before `worktree remove`, no stop result is thrown away with `$null =`, and the finally stop is conditional on the disable."""
    retire = (ROOT / "tools" / "coordination" / "Retire-LaneWorktree.ps1").read_text(encoding="utf-8")
    body = retire[retire.index("function Invoke-RetireLaneWorktree"):retire.index("function Invoke-SweepMergedLaneWorktrees")]
    assert "$null = Stop-LaneWorktreeFsmonitor" not in body and "$null = Disable-LaneWorktreeFsmonitor" not in body
    assert body.index("$d.fsmonitorStop.remove =") < body.index("'worktree', 'remove'")
    finally_block = body[body.index("} finally {"):]
    assert "$d.fsmonitorStop.disable -eq 'disabled'" in finally_block and "not-run: disable succeeded" in finally_block
    assert finally_block.index("not-run: disable succeeded") < finally_block.index("Stop-LaneWorktreeFsmonitor -WorkDir $wd")


def test_invoke_lane_stops_the_daemon_when_the_lane_ends_with_the_worktree_kept():
    """A relaunched worktree without extensions.worktreeConfig cannot be disabled, so the lane's own status restarts the daemon after the launch-time
    stop; with no -RetireWorktree nothing else ends it. r2 (sol r1 blocker): the stop has to come AFTER the last git call that touches the worktree
    (the post-exit rev-parse and tracked-dirt status), not merely after the retire and sweep blocks, and before the receipt is built."""
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    tail = lane[lane.index("Invoke-SweepMergedLaneWorktrees -RepoRoot"):]
    assert "Stop-LaneWorktreeFsmonitor -WorkDir $WorkDir" in tail, "Invoke-Lane.ps1 never stops the worktree's daemon at lane end"
    assert not fsmon_end_stop_violation(lane), "a git command runs in Invoke-Lane.ps1 after the lane-end daemon stop"
    stop = lane.rfind(FSMON_END_STOP)
    assert lane.index("$dirtyCheckReason = $null") < stop < lane.index("$receipt = [ordered]@{"), "the lane-end stop must sit after the post-exit dirty check and before the receipt"
    # The stop result is recorded, not discarded (FSMONITOR-STOP-RESULT-VISIBILITY-1).
    assert "fsmonitorStop = $fsmonitorStop" in lane and lane.count("$null = Stop-LaneWorktreeFsmonitor -WorkDir $WorkDir") == 1, "only the launch-time stop may discard its result"


def test_invoke_lane_closes_its_kill_on_close_job_before_the_lane_end_stop():
    """LANE-FSMONITOR-FOLLOWUPS-1 (c), evidence pin (no behaviour change). For a CLAUDE-engine lane, a descendant cannot restart fsmonitor between the
    job close and the lane-end stop because the job's only limit is KILL_ON_JOB_CLOSE (0x2000): no BREAKAWAY_OK (0x800) or SILENT_BREAKAWAY_OK
    (0x1000), so no descendant can leave it, and closing the handle kills every one. The first close sits at the top of the finally block, ahead of
    the retire gate, the sweep, the post-exit dirty check and the lane-end stop. What this does NOT cover: (1) a Codex-engine lane, which is started
    without a job object (the job exists only on the Claude branch), so this ordering says nothing about its descendants; (2) a process started
    OUTSIDE the job (WMI, a scheduled task, COM). Both are the open question in LANE-FSMONITOR-DESCENDANT-RESTART-1."""
    lane = FSMON_LANE_TEXT
    assert "value.BasicLimitInformation.LimitFlags=0x2000;" in lane, "the job limit changed; re-derive whether a descendant can now break away"
    finally_at = lane.index("# Cleanup must precede all receipt construction and I/O")
    first_close = lane.index("[MlvLaneJob]::CloseHandle($jobHandle)", finally_at)
    assert first_close - finally_at < 400, "the job close is no longer the first act of the finally block"
    stop = lane.rfind(FSMON_END_STOP)
    assert first_close < lane.index("Invoke-RetireLaneWorktree -WorkDir $WorkDir") < stop
    assert first_close < lane.index("Invoke-SweepMergedLaneWorktrees -RepoRoot") < stop


@pytest.mark.parametrize(
    "late_git",
    [
        "$late = Get-TrackedDirtyContentIdentity -WorkDir $WorkDir",
        "$late = Invoke-GitCaptureUtf8 -WorkDir $WorkDir -GitArgs @('status')",
        "& git -C $WorkDir status --porcelain",
        "$late = git -C $WorkDir status",
    ],
    ids=["tracked-dirt-helper", "capture-helper", "amp-git", "assigned-bare-git"],
)
def test_fsmonitor_end_stop_pin_catches_a_git_call_placed_after_the_stop(late_git):
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    anchor = "$receipt = [ordered]@{"
    assert anchor in lane, "the receipt anchor moved; re-pin this test"
    assert fsmon_end_stop_violation(lane.replace(anchor, late_git + "\n" + anchor, 1)), "the pin passes a git call after the lane-end stop: " + late_git


def test_fsmonitor_end_stop_pin_catches_the_r1_order():
    """The r1 head (bcc587c5) stopped the daemon before `$processEnded =` and ahead of the post-exit status. Rebuild that order from the shipped text."""
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    stop_block = lane[lane.index("$fsmonitorStop = $null"):lane.index("# LANE-NO-BACKGROUND-END-TURN-1 round 7 (sol major 3)")]
    moved = lane.replace(stop_block, "")
    moved = moved.replace("$processEnded = ($exitCode -ne -999)", "try { $null = Stop-LaneWorktreeFsmonitor -WorkDir $WorkDir } catch { }\n$processEnded = ($exitCode -ne -999)", 1)
    assert "try { $null = Stop-LaneWorktreeFsmonitor" in moved
    assert fsmon_end_stop_violation(moved), "the pin accepts the r1 order: stop first, then the post-exit status restarts the daemon"


# FSMONITOR-LANE-PIN-BARE-GIT-1: the order pin above looks for ONE git shape (`$x = Invoke-GitCaptureUtf8`), so a bare `& git ...`, `git status`, an
# unassigned or nested Invoke-GitCaptureUtf8, a helper that wraps it, or Start-Process git placed BEFORE the disable would pass. This helper is
# the pin's decision: does the text run a git command ahead of the disable?
FSMON_DISABLE_LINE = "$null = Disable-LaneWorktreeFsmonitor -WorkDir $WorkDir"
FSMON_INSERT_BEFORE = "try {\n    . (Join-Path $PSScriptRoot 'lane-fsmonitor.ps1')"


# Every way Invoke-Lane.ps1 starts git: `& git`, `& git.exe`, `& $gitExe`, a bare `git ...` command, Start-Process, cmd /c, Invoke-Expression, a
# ProcessStartInfo whose FileName is git, Process.Start('git'). A helper that wraps one of these (Invoke-GitCaptureUtf8, and whatever calls it) is git
# too, found by name below, so a call through a helper counts like the raw shape.
FSMON_GIT_SHAPES = (
    r"&[ \t]*['\"]?[^\s'\"|;)]*\bgit(?:\.exe)?['\"]?(?=[\s;)|]|$)",
    r"&[ \t]*(['\"])[^'\"\n]*\bgit(?:\.exe)?\1",  # & 'C:\Program Files\Git\cmd\git.exe' (a quoted path may hold spaces)
    r"&[ \t]*\$\{?\w*git\w*\b",
    r"(?:^|[;{(|=])[ \t]*git(?:\.exe)?[ \t]+[-\w@$]",  # git -C x | git @splat | git $argv | git $args
    r"\bStart-Process\b[^\n]*\bgit\b",
    r"\bStart-Process\b[ \t]+(?:-FilePath[ \t]+)?\$\w*git\w*\b",  # Start-Process $gitExe 'status'
    r"\bStart-Process\b[^\n]*-FilePath[ \t]+\$\w*git\w*\b",
    r"\b(?:cmd|cmd\.exe)[ \t]+/c\b[^\n]*\bgit\b",
    r"\b(?:Invoke-Expression|iex)\b[^\n]*\bgit\b",
    r"\bProcess\]::Start\([ \t]*['\"][^'\"]*git",
    r"\.FileName[ \t]*=[ \t]*['\"][^'\"]*\bgit(?:\.exe)?['\"]",
    r"&[ \t]*\$?\([^)\n]*\bgit\b",  # & (Get-Command git) -C ...   and   & $(Get-Command git) -C ...
)
# A bare `git ...` starts a statement after ; { ( | or `=` (`$out = git status`). Matching is case-insensitive: PowerShell is.
FSMON_GIT_RE = re.compile("|".join("(?:%s)" % s for s in FSMON_GIT_SHAPES), re.M | re.I)
# `function` may be indented (nested in a try/if) and its opening brace may be on the next line. Group 1 is the indent (the closing brace sits at
# the same indent), group 2 the name.
FSMON_FUNCTION_RE = re.compile(
    r"^([ \t]*)function[ \t]+([\w-]+)\b[^\n]*?\n?[ \t]*(?:\{[ \t]*\r?\n.*?^\1\}[ \t]*\r?$|\{[^\n]*\}[ \t]*\r?$)", re.M | re.S | re.I
)
FSMON_STATEMENT_PREFIX = ";{(|= \t\r\n"

# LANE-FSMONITOR-FOLLOWUPS-1 (a): names that STAND FOR git, found by reading the script's own assignments. `$tool = 'git'` / `$g = (Get-Command git).Source`
# make `& $tool ...` and `Start-Process $tool` git calls whatever the variable is called, and `Set-Alias g git` makes a bare `g ...` one. A name
# that is computed, read from the environment or returned by a helper is out of reach of a lexical scan (see FSMON_INDIRECT_KNOWN_GAPS), and so is a
# name that is reassigned to git after a non-git value, or held in a scope-qualified variable ($script:g, $global:g) or a `-Scope`d alias. The
# discovery stays syntax-limited on purpose (LANE-FSMONITOR-FOLLOWUPS-2): those shapes are pinned as misses, not chased.
FSMON_GIT_VALUE = (
    r"(?:['\"](?:[^'\"\n]*[\\/])?git(?:\.exe)?['\"]"
    r"|\(?[ \t]*Get-Command[ \t]+(?:-Name[ \t]+)?['\"]?(?:[^\s'\"|)]*[\\/])?git(?:\.exe)?(?![\w.-]))"
)
FSMON_GIT_VAR_RE = re.compile(r"\$(\w+)[ \t]*=[ \t]*" + FSMON_GIT_VALUE, re.I)
FSMON_GIT_ALIAS_RE = re.compile(
    r"\b(?:Set|New)-Alias\b[ \t]+(?:-Name[ \t]+)?(\w+)[ \t]+(?:-Value[ \t]+)?['\"]?(?:[^\s'\"]*[\\/])?git(?:\.exe)?['\"]?(?=\s|$)", re.I
)


def fsmon_alias_git_re(code):
    """Regex matching a call through a variable or alias that stands for git, or None when the script defines none."""
    variables = sorted({m.group(1) for m in FSMON_GIT_VAR_RE.finditer(code)})
    aliases = sorted({m.group(1) for m in FSMON_GIT_ALIAS_RE.finditer(code)})
    parts = []
    if variables:
        names = "|".join(re.escape(v) for v in variables)
        parts += [
            r"&[ \t]*\$\{?(?:%s)\}?(?![\w])" % names,
            r"\bStart-Process\b[ \t]+(?:-FilePath[ \t]+)?\$(?:%s)(?![\w])" % names,
            r"\bStart-Process\b[^\n]*-FilePath[ \t]+\$(?:%s)(?![\w])" % names,
        ]
    if aliases:
        names = "|".join(re.escape(a) for a in aliases)
        parts += [r"(?:^|[;{(|=])[ \t]*(?:%s)(?=[ \t]|$)" % names, r"&[ \t]*(?:%s)(?![\w-])" % names]
    return re.compile("|".join("(?:%s)" % p for p in parts), re.M | re.I) if parts else None


def fsmon_blank(text, pattern, flags=0):
    """Replace every match with spaces, keeping newlines, so offsets in the result are offsets in the original."""
    return re.sub(pattern, lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=flags)


def fsmon_code_mask(text):
    """Per-character flags, True where the character is PowerShell code and False inside a quoted string or a # comment (a trailing comment on a
    code line included). Returns (flags, ended_in_code); a False second value means the lexer lost sync. Block comments and here-strings are
    blanked by the caller first."""
    flags = [True] * len(text)
    state = None
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        if state is None:
            if ch == "#" and (i == 0 or text[i - 1] in " \t\r\n;{()}"):
                end = text.find("\n", i)
                end = n if end < 0 else end
                for k in range(i, end):
                    flags[k] = False
                i = end
                continue
            if ch in "'\"":
                state = ch
                flags[i] = False
        else:
            flags[i] = False
            if state == '"' and ch == "`":
                if i + 1 < n:
                    flags[i + 1] = False
                i += 2
                continue
            if ch == state:
                state = None
        i += 1
    return flags, state is None


def fsmon_git_invocation_offsets(lane_text):
    """Offsets of the top-level (outside any function body) places in a PowerShell script that start git, directly or through a helper. A match
    counts only when its first token is code: a git mention in a quoted string or after a # comment marker does not."""
    code = fsmon_blank(lane_text, r"<#.*?#>", re.S)
    code = fsmon_blank(code, r"@(['\"])[ \t]*\r?\n.*?\n\1@", re.S)
    flags, _ = fsmon_code_mask(code)

    def live(match, text):
        i = match.start()
        while i < match.end() and text[i] in FSMON_STATEMENT_PREFIX:
            i += 1
        return i if i < len(flags) and flags[i] else None

    def mention(name):
        return re.compile(r"(?<![\w-])%s(?![\w-])" % re.escape(name), re.I)

    alias_re = fsmon_alias_git_re(code)

    def git_matches(text, lo=0, hi=None):
        hi = len(text) if hi is None else hi
        for rx in (FSMON_GIT_RE, alias_re):
            if rx is not None:
                yield from rx.finditer(text, lo, hi)

    spans = {m.group(2).lower(): (m.start(), m.end()) for m in FSMON_FUNCTION_RE.finditer(code)}
    wrappers = {n for n, (lo, hi) in spans.items() if any(live(m, code) is not None for m in git_matches(code, lo, hi))}
    while True:
        more = {
            n for n, (lo, hi) in spans.items()
            if n not in wrappers and any(live(m, code) is not None for w in wrappers for m in mention(w).finditer(code, lo, hi))
        }
        if not more:
            break
        wrappers |= more
    top = fsmon_blank(code, FSMON_FUNCTION_RE.pattern, FSMON_FUNCTION_RE.flags)
    hits = [live(m, top) for m in git_matches(top)]
    for w in wrappers:
        hits += [live(m, top) for m in mention(w).finditer(top)]
    return sorted(h for h in hits if h is not None)


def fsmon_lane_pin_violation(lane_text):
    disable = lane_text.index(FSMON_DISABLE_LINE)
    hits = fsmon_git_invocation_offsets(lane_text)
    return not hits or hits[0] < disable


FSMON_END_STOP = "Stop-LaneWorktreeFsmonitor -WorkDir $WorkDir"


def fsmon_end_stop_violation(lane_text):
    """True when the lane-end stop is missing or any top-level git call comes after it (a later `git status` restarts the daemon it just stopped)."""
    stop = lane_text.rfind(FSMON_END_STOP)
    hits = fsmon_git_invocation_offsets(lane_text)
    return stop < 0 or stop <= lane_text.index(FSMON_DISABLE_LINE) or bool(hits and hits[-1] > stop)


def test_fsmonitor_lane_pin_accepts_the_shipped_invoke_lane():
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    assert not fsmon_lane_pin_violation(lane)


@pytest.mark.parametrize(
    "git_call",
    [
        "$null = Invoke-GitCaptureUtf8 -WorkDir $WorkDir -GitArgs @('status')",
        "& git -C $WorkDir status --porcelain",
        "& git.exe -C $WorkDir status --porcelain",
        "git -C $WorkDir status --porcelain",
        "Invoke-GitCaptureUtf8 -WorkDir $WorkDir -GitArgs @('status')",
        "if ((Invoke-GitCaptureUtf8 -WorkDir $WorkDir -GitArgs @('status')).ok) { }",
        "$dirt = Get-TrackedDirtyContentIdentity $WorkDir",
        "Start-Process -FilePath git -ArgumentList 'status' -Wait",
        "& $gitExe -C $WorkDir status",
        "[void][System.Diagnostics.Process]::Start('git', 'status')",
    ],
    ids=["assigned-helper", "amp-git", "amp-git-exe", "bare-git", "unassigned-helper", "nested-helper", "wrapper-helper", "start-process", "amp-variable", "process-start"],
)
def test_fsmonitor_lane_pin_catches_a_git_command_inserted_before_the_disable(git_call):
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    assert FSMON_INSERT_BEFORE in lane, "the insertion anchor moved; re-pin this test"
    mutated = lane.replace(FSMON_INSERT_BEFORE, git_call + "\n" + FSMON_INSERT_BEFORE, 1)
    assert fsmon_lane_pin_violation(mutated), "the pin passes a lane script that runs git before the disable: " + git_call


# FSMONITOR-PIN-POWERSHELL-LEXING-1 / FSMONITOR-LANE-PIN-ASSIGNED-BARE-GIT-1 (r2): the scanner has to read PowerShell the way PowerShell does.
@pytest.mark.parametrize(
    "git_call",
    [
        "$out = git -C $WorkDir status --porcelain",
        "$out = (git -C $WorkDir status)",
        "& (Get-Command git) -C $WorkDir status",
        "& (Get-Command git.exe -ErrorAction Stop).Source -C $WorkDir status",
        "invoke-gitcaptureutf8 -WorkDir $WorkDir -GitArgs @('status')",
        "INVOKE-GITCAPTUREUTF8 -WorkDir $WorkDir -GitArgs @('status')",
        "$dirt = get-trackeddirtycontentidentity $WorkDir",
        "GIT -C $WorkDir status",
        "$x = 'a' # note\n& git -C $WorkDir status",
        "Write-Host \"it's\"; & git -C $WorkDir status",
    ],
    ids=[
        "assigned-bare-git", "paren-bare-git", "amp-get-command", "amp-get-command-exe", "lowercase-helper", "uppercase-helper", "lowercase-wrapper",
        "uppercase-bare-git", "code-after-trailing-comment", "code-after-apostrophe-string",
    ],
)
def test_fsmonitor_lane_pin_reads_powershell_lexing_shapes(git_call):
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    mutated = lane.replace(FSMON_INSERT_BEFORE, git_call + "\n" + FSMON_INSERT_BEFORE, 1)
    assert fsmon_lane_pin_violation(mutated), "the pin passes a lane script that runs git before the disable: " + git_call


# LANE-FSMONITOR-FOLLOWUPS-1 (a): the scanner is a regex over PowerShell text, so it is syntax-limited. These pin the indirect and aliased spellings of
# "run git" it must catch (each one a probed shape, see FSMON_INDIRECT_CAUGHT) and name the ones it cannot (FSMON_INDIRECT_KNOWN_GAPS). Detection
# is NOT claimed exhaustive: a name that is computed at run time or read from the environment hides git from any lexical scan.
# 30 entries: 13 already caught before LANE-FSMONITOR-FOLLOWUPS-1 plus 17 it added (the #524 commit message says 31; the table holds 30, pinned below).
FSMON_INDIRECT_CAUGHT = {
    # already caught before this card; pinned so a later regex edit cannot drop them
    "var-assigned-from-get-command": "$git = (Get-Command git.exe).Source\n& $git -C $WorkDir status",
    "amp-fullpath-unquoted": "& C:\\Git\\cmd\\git.exe -C $WorkDir status",
    "amp-fullpath-dq-env": "& \"$env:ProgramFiles\\Git\\cmd\\git.exe\" -C $WorkDir status",
    "start-process-fullpath": "Start-Process -FilePath 'C:\\Program Files\\Git\\cmd\\git.exe' -ArgumentList 'status'",
    "splat-amp-git": "$a = @('-C', $WorkDir, 'status')\n& git @a",
    "splat-amp-var-gitexe": "$a = @('-C', $WorkDir, 'status')\n& $gitExe @a",
    "amp-var-named-for-git-path": "$gitPath = 'C:\\Git\\cmd\\git.exe'\n& $gitPath status",
    "bare-git-with-splat-after-flag": "git -C $WorkDir @a",
    "scriptblock-amp": "& { git -C $WorkDir status }",
    "invoke-expression-string": "Invoke-Expression 'git -C $WorkDir status'",
    "cmd-c": "cmd /c git -C $WorkDir status",
    "process-start-info": "$psi = New-Object Diagnostics.ProcessStartInfo\n$psi.FileName = 'git'",
    "process-start-fullpath": "[void][Diagnostics.Process]::Start('C:\\Git\\cmd\\git.exe', 'status')",
    # extended by this card (RED on the previous scanner)
    "amp-fullpath-sq-with-space": "& 'C:\\Program Files\\Git\\cmd\\git.exe' -C $WorkDir status",
    "amp-fullpath-dq-with-space": "& \"C:\\Program Files\\Git\\cmd\\git.exe\" -C $WorkDir status",
    "amp-braced-variable": "& ${gitExe} -C $WorkDir status",
    "amp-subexpression-get-command": "& $(Get-Command git.exe) -C $WorkDir status",
    "start-process-variable-named-for-git": "Start-Process -FilePath $gitExe -ArgumentList 'status'",
    "start-process-positional-variable": "Start-Process $gitExe 'status'",
    "bare-git-splat": "$a = @('-C', $WorkDir, 'status')\ngit @a",
    "bare-git-exe-splat": "$a = @('-C', $WorkDir, 'status')\ngit.exe @a",
    "bare-git-array-variable": "$a = @('status')\ngit $a",
    "bare-git-args-variable": "git $args",
    "iex-alias": "iex 'git -C $WorkDir status'",
    "set-alias-to-git": "Set-Alias g git\ng -C $WorkDir status",
    "new-alias-named-to-git-exe": "New-Alias -Name gg -Value git.exe\ngg status",
    "variable-holding-git-name-called-with-amp": "$tool = 'git'\n& $tool -C $WorkDir status",
    "variable-from-get-command-called-with-amp": "$g = (Get-Command git).Source\n& $g -C $WorkDir status",
    "variable-holding-git-name-splatted": "$tool = 'git'\n$a = @('-C', $WorkDir, 'status')\n& $tool @a",
    "variable-holding-git-name-in-start-process": "$tool = 'git'\nStart-Process $tool 'status'",
}
# Spellings no lexical scan can resolve: the git name is computed, read from the environment or returned by a function. Each is asserted to be a MISS
# so the gap stays visible; when one is closed, this assertion fails and the entry moves to FSMON_INDIRECT_CAUGHT.
FSMON_INDIRECT_KNOWN_GAPS = {
    "computed-name": "& (\"gi\" + \"t\") -C $WorkDir status",
    "environment-supplied-path": "& $env:GIT_EXE -C $WorkDir status",
    "variable-from-helper-result": "$exe = Find-Tool 'vcs'\n& $exe -C $WorkDir status",
    "variable-from-other-variable": "$tool = $global:Vcs\n& $tool -C $WorkDir status",
    # LANE-FSMONITOR-FOLLOWUPS-2: the discovery reads each assignment on its own line and does not follow a name through scopes or reassignment
    "alias-reassigned-to-git-by-command": "New-Alias g ls\nSet-Alias g (Get-Command git)\ng -C $WorkDir status",
    "alias-reassigned-from-environment": "Set-Alias g ls\nSet-Alias g $env:GIT_EXE\ng -C $WorkDir status",
    "variable-reassigned-from-git-named-variable": "$tool = 'ls'\n$tool = $gitExe\n& $tool -C $WorkDir status",
    "script-scoped-variable": "$script:g = 'git'\n& $script:g -C $WorkDir status",
    "global-scoped-variable-from-get-command": "$global:tool = (Get-Command git).Source\n& $global:tool -C $WorkDir status",
    "alias-with-scope-before-name": "Set-Alias -Scope Global -Name g -Value git\ng -C $WorkDir status",
}
# The opposite direction: the discovery also reads an alias or variable out of a `#` line comment, so a COMMENTED-OUT assignment makes the later call
# look like git. That over-detects (a lane script gets refused a pin it would pass), which is the safe side; pinned so nobody mistakes it for a miss.
# A <# block comment #> is blanked before discovery and is not read (see the unrelated-commands test).
FSMON_INDIRECT_OVERREADS = {
    "commented-out-alias": "# Set-Alias g git\ng -C $WorkDir status",
    "commented-out-variable": "# $tool = 'git'\n& $tool -C $WorkDir status",
    "reassigned-away-from-git": "$tool = 'git'\n$tool = 'ls'\n& $tool -C $WorkDir",
}
FSMON_LANE_TEXT =(ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")


@pytest.mark.parametrize("git_call", list(FSMON_INDIRECT_CAUGHT.values()), ids=list(FSMON_INDIRECT_CAUGHT))
def test_fsmonitor_lane_pin_catches_indirect_and_aliased_git_before_the_disable(git_call):
    assert FSMON_INSERT_BEFORE in FSMON_LANE_TEXT, "the insertion anchor moved; re-pin this test"
    mutated = FSMON_LANE_TEXT.replace(FSMON_INSERT_BEFORE, git_call + "\n" + FSMON_INSERT_BEFORE, 1)
    assert fsmon_lane_pin_violation(mutated), "the pin passes a lane script that runs git before the disable: " + git_call


@pytest.mark.parametrize("git_call", list(FSMON_INDIRECT_CAUGHT.values()), ids=list(FSMON_INDIRECT_CAUGHT))
def test_fsmonitor_end_stop_pin_catches_indirect_and_aliased_git_after_the_stop(git_call):
    anchor = "$receipt = [ordered]@{"
    assert anchor in FSMON_LANE_TEXT, "the receipt anchor moved; re-pin this test"
    assert fsmon_end_stop_violation(FSMON_LANE_TEXT.replace(anchor, git_call + "\n" + anchor, 1)), "the pin passes a git call after the lane-end stop: " + git_call


@pytest.mark.parametrize("git_call", list(FSMON_INDIRECT_KNOWN_GAPS.values()), ids=list(FSMON_INDIRECT_KNOWN_GAPS))
def test_fsmonitor_lane_pin_known_gaps_are_misses_on_purpose(git_call):
    """KNOWN GAP, expected miss. A scan of the text cannot see that these start git. If this fails, the scanner learned the shape: move it to
    FSMON_INDIRECT_CAUGHT rather than deleting the case."""
    mutated = FSMON_LANE_TEXT.replace(FSMON_INSERT_BEFORE, git_call + "\n" + FSMON_INSERT_BEFORE, 1)
    assert not fsmon_lane_pin_violation(mutated), "known gap closed; promote it to FSMON_INDIRECT_CAUGHT: " + git_call


@pytest.mark.parametrize("git_call", list(FSMON_INDIRECT_OVERREADS.values()), ids=list(FSMON_INDIRECT_OVERREADS))
def test_fsmonitor_lane_pin_over_reads_a_commented_or_reassigned_away_alias_on_purpose(git_call):
    """KNOWN OVER-DETECTION, safe direction. The discovery is syntax-limited, so it takes a commented-out alias or a variable later reassigned to a
    non-git value for a name that stands for git. If this fails, the discovery got smarter: move the case to the not-git list."""
    mutated = FSMON_LANE_TEXT.replace(FSMON_INSERT_BEFORE, git_call + "\n" + FSMON_INSERT_BEFORE, 1)
    assert fsmon_lane_pin_violation(mutated), "the discovery stopped over-reading; move this case to the unrelated-commands test: " + git_call


def test_fsmonitor_indirect_caught_table_holds_30_shapes():
    """LANE-FSMONITOR-FOLLOWUPS-2 (d): the #524 commit message said 31; the table has 30 (13 earlier + 17 added). Update the comment above the table
    when you add a shape."""
    assert len(FSMON_INDIRECT_CAUGHT) == 30, len(FSMON_INDIRECT_CAUGHT)


@pytest.mark.parametrize(
    "not_git",
    [
        "$tool = 'ls'\n& $tool -C $WorkDir",
        "Set-Alias ll Get-ChildItem\nll $WorkDir",
        "$tool = 'github-cli'\n& $tool status",
        "Start-Process notepad $gitNotes",
        "Write-Host 'git $args'",
        "<# Set-Alias g git #>\ng -C $WorkDir status",
    ],
    ids=["variable-holds-other-tool", "alias-to-other-command", "variable-holds-name-merely-containing-git", "start-process-other-tool", "string-mention", "block-commented-alias"],
)
def test_fsmonitor_lane_pin_indirect_shapes_do_not_flag_unrelated_commands(not_git):
    mutated = FSMON_LANE_TEXT.replace(FSMON_INSERT_BEFORE, not_git + "\n" + FSMON_INSERT_BEFORE, 1)
    assert not fsmon_lane_pin_violation(mutated), "an unrelated command was read as git: " + not_git


# A helper is git too, so a CALL ahead of the disable counts wherever the helper is defined and however it is spelled.
FSMON_HELPER_DEFINITIONS = [
    "if ($true) {\n    function Run-It {\n        & git -C $WorkDir status\n    }\n}",
    "  Function Run-It {\n    & git -C $WorkDir status\n  }",
    "function Run-It\n{\n    & git -C $WorkDir status\n}",
    "FUNCTION Run-It\r\n{\r\n    & git -C $WorkDir status\r\n}",
    "function run-it { & git -C $WorkDir status }",
]
FSMON_HELPER_IDS = ["indented", "indented-capital", "next-line-brace", "next-line-brace-crlf-upper", "one-line-lowercase"]


@pytest.mark.parametrize("definition", FSMON_HELPER_DEFINITIONS, ids=FSMON_HELPER_IDS)
def test_fsmonitor_lane_pin_finds_a_helper_call_before_the_disable_however_the_helper_is_defined(definition):
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    mutated = lane.replace(FSMON_INSERT_BEFORE, "Run-It\n" + FSMON_INSERT_BEFORE, 1) + "\n" + definition + "\n"
    assert fsmon_lane_pin_violation(mutated), "the pin passes a call to a git helper before the disable: " + definition


@pytest.mark.parametrize("definition", FSMON_HELPER_DEFINITIONS, ids=FSMON_HELPER_IDS)
def test_fsmonitor_lane_pin_ignores_a_helper_that_is_defined_before_the_disable_but_never_called_there(definition):
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    mutated = lane.replace(FSMON_INSERT_BEFORE, definition + "\n" + FSMON_INSERT_BEFORE, 1)
    assert not fsmon_lane_pin_violation(mutated), "a function body that only defines git work was read as a top-level git call: " + definition


@pytest.mark.parametrize(
    "not_git",
    [
        "$x = 1 # & git -C $WorkDir status",
        "$x = 1 # Invoke-GitCaptureUtf8 -WorkDir $WorkDir",
        "Write-Host \"about to run: & git status\"",
        "Write-Host 'then; git status'",
        "Write-Host \"a; git status; b\"",
        "Write-Host \"escaped \\`\" & git status\"",
        "$msg = \"call Invoke-GitCaptureUtf8 later\"",
        "function Run-It {\n    # & git status\n    'git status'\n}\nRun-It",
    ],
    ids=["trailing-comment-amp", "trailing-comment-helper", "dq-string-amp", "sq-string-semicolon", "dq-string-semicolon", "escaped-quote-string", "helper-name-in-string", "comment-and-string-in-function"],
)
def test_fsmonitor_lane_pin_ignores_a_git_mention_in_a_comment_or_a_string(not_git):
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    mutated = lane.replace(FSMON_INSERT_BEFORE, not_git + "\n" + FSMON_INSERT_BEFORE, 1)
    assert not fsmon_lane_pin_violation(mutated), "a comment or string was read as a git call: " + not_git


def test_fsmonitor_lexer_stays_in_sync_over_the_shipped_lane_script():
    lane = (ROOT / "tools" / "coordination" / "Invoke-Lane.ps1").read_text(encoding="utf-8")
    code = fsmon_blank(lane, r"<#.*?#>", re.S)
    code = fsmon_blank(code, r"@(['\"])[ \t]*\n.*?\n\1@", re.S)
    flags, ended_in_code = fsmon_code_mask(code)
    assert ended_in_code, "the lexer ended inside a string: it lost sync with Invoke-Lane.ps1"
    assert not fsmon_lane_pin_violation(lane) and not fsmon_end_stop_violation(lane)


# --- MERGE-GROUP-EXPORT-LANDED-RUN-SELECT-1: Select-MergeGroupJobsRun in Invoke-Workstream.ps1 --------
# Owed on PR #732 (ACK 6544553789, Grok G1). On a merge-queue repo the newest completed merge_group run
# can be an EJECTED queue entry whose headSha never landed on master. The hosted-evidence export used to
# fetch the job graph of runs[0] (newest by createdAt) and call it "newest", so a reader could take a
# non-landed run's jobs for master's CI. The selector is pure, so it is extracted by AST and run over
# fixture rows; Invoke-Workstream itself is never executed (it reads the live queue and writes into real
# .claude-state).

MGRS_TIP = "a" * 40
MGRS_OTHER = "b" * 40
MGRS_EJECTED = "c" * 40
MGRS_LABEL_LANDED = "landed (headSha = local refs/remotes/fork/master tip; the local tip can lag hosted master)"


def _mgrs_newer(n):
    return "; %d newer completed run(s) not at the local tip" % n
MGRS_LABEL_SUCCESS = "newest success; may be a non-landed queue entry"
MGRS_LABEL_NEWEST = "newest by createdAt; may be a non-landed queue entry"


def _mgrs_row(run_id, created, sha, conclusion):
    return {"databaseId": run_id, "createdAt": created, "headSha": sha, "conclusion": conclusion, "displayTitle": "t"}


def _mgrs_select(tmp_path, rows, tip, env=None):
    """Run the real function over fixture rows; return {'id': databaseId, 'label': ...} or None."""
    fn = _extract_ps_function(tmp_path, WORKSTREAM, "Select-MergeGroupJobsRun")
    rows_file = tmp_path / "rows.json"
    rows_file.write_text(json.dumps(rows), encoding="utf-8")
    harness = tmp_path / "mgrs-harness.ps1"
    harness.write_text(
        "$ErrorActionPreference='Stop'\n" + fn +
        "\n$rows=@(Get-Content -LiteralPath '" + str(rows_file).replace("'", "''") + "' -Raw | ConvertFrom-Json)\n"
        "$pick = Select-MergeGroupJobsRun -Runs $rows -MasterSha '" + tip.replace("'", "''") + "'\n"
        "if ($null -eq $pick) { 'NONE' } else { ([pscustomobject]@{ id = $pick.Run.databaseId; label = $pick.Label } | ConvertTo-Json -Compress) }\n",
        encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True, env=env)
    assert out.returncode == 0, out.stdout + out.stderr
    text = out.stdout.strip()
    return None if text == "NONE" else json.loads(text)


def test_an_ejected_newest_merge_group_entry_loses_to_the_older_landed_run(tmp_path):
    rows = [
        _mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_EJECTED, "failure"),   # newest, never landed
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success"),       # landed
        _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_OTHER, "success"),
    ]
    # r2 (adversary A2): the ejected newest FAILURE is a newer completed off-tip run too, so it is counted.
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _mgrs_newer(1)}


def test_a_newer_success_not_at_the_local_tip_puts_a_stale_ref_caveat_in_the_landed_label(tmp_path):
    """adversary A1: the tip is read from the LOCAL fork/master, which can lag hosted master. A newer
    successful run whose headSha is not the local tip may be the real landed run, so the label must
    say the local ref may lag instead of asserting 'landed' flatly. An ejected newest FAILURE (the
    ordinary case above) is counted as well since r2 (A2)."""
    rows = [
        _mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_EJECTED, "success"),
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "failure"),
    ]
    picked = _mgrs_select(tmp_path, rows, MGRS_TIP)
    assert picked["id"] == 200
    assert picked["label"].startswith(MGRS_LABEL_LANDED), picked
    assert picked["label"] == MGRS_LABEL_LANDED + _mgrs_newer(1), picked
    assert "the local tip can lag hosted master" in picked["label"], picked


def test_a_newer_off_tip_run_whose_conclusion_is_failure_still_puts_the_caveat_in_the_label(tmp_path):
    """adversary A2 (r1 a211ccf4): a landed run that was RERUN and now reads failure sits at a newer
    createdAt on a headSha that is not the local tip. The r1 caveat counted only conclusion == success, so
    this gave no caveat. Every newer completed off-tip run counts."""
    rows = [
        _mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_OTHER, "failure"),
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success"),
    ]
    picked = _mgrs_select(tmp_path, rows, MGRS_TIP)
    assert picked["id"] == 200
    assert picked["label"].endswith(_mgrs_newer(1)), picked


def test_two_newer_off_tip_runs_of_mixed_conclusions_are_both_counted(tmp_path):
    rows = [
        _mgrs_row(400, "2026-10-31T18:00:00Z", MGRS_EJECTED, "cancelled"),
        _mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_OTHER, "success"),
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success"),
        _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_EJECTED, "failure"),   # OLDER than the landed run: not counted
    ]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _mgrs_newer(2)}


def test_a_stale_local_tip_with_no_newer_run_in_the_sample_still_carries_the_lag_caveat(tmp_path):
    """adversary A2 / Dot #734: the sample may simply not contain the run that landed after the local tip.
    A missing newer run does not prove freshness, so the exact-match label names its source and the lag
    caveat even when nothing newer is in the sample, and carries no newer-run count."""
    rows = [
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success"),
        _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_OTHER, "success"),
    ]
    picked = _mgrs_select(tmp_path, rows, MGRS_TIP)
    assert picked == {"id": 200, "label": MGRS_LABEL_LANDED}, picked
    assert "local refs/remotes/fork/master tip" in picked["label"]
    assert "the local tip can lag hosted master" in picked["label"]
    assert "newer completed run" not in picked["label"]


def test_the_newest_of_several_landed_merge_group_runs_is_taken(tmp_path):
    rows = [
        _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_TIP, "success"),
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success"),
    ]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED}


def test_no_landed_merge_group_run_falls_to_the_newest_success_with_the_hedged_label(tmp_path):
    rows = [
        _mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_EJECTED, "failure"),
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "success"),
        _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_OTHER, "success"),
    ]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_SUCCESS}


def test_only_failed_merge_group_runs_fall_to_newest_by_created_at_with_the_hedged_label(tmp_path):
    rows = [
        _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_OTHER, "failure"),
        _mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_EJECTED, "cancelled"),
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "failure"),
    ]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 300, "label": MGRS_LABEL_NEWEST}


def test_an_unreadable_master_tip_skips_the_landed_rule(tmp_path):
    rows = [
        _mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_EJECTED, "failure"),
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success"),
    ]
    # tip unknown: the row that happens to carry the tip sha cannot be called landed; the success rule applies.
    assert _mgrs_select(tmp_path, rows, "") == {"id": 200, "label": MGRS_LABEL_SUCCESS}


def test_no_merge_group_rows_selects_nothing(tmp_path):
    assert _mgrs_select(tmp_path, [], MGRS_TIP) is None


def test_the_merge_group_export_uses_the_selector_and_names_its_label_not_a_fixed_newest():
    """Source pin for the call site (the dispatcher is not executed under test): the old runs[0] choice and
    the fixed 'newest by createdAt' row text must be gone, the master tip must be read locally, and a
    failed tip read must never throw out of the export."""
    text = WORKSTREAM.read_text(encoding="utf-8")
    assert "$runs[0]" not in text, "the export still takes the newest run by createdAt"
    assert "Select-MergeGroupJobsRun -Runs $runs -MasterSha $tipSha -TipReason $tipReason" in text
    assert "newest by createdAt)" not in text, "the jobs row still hard-codes the label"
    assert "$($pick.Label))" in text, "the jobs row does not carry the selector's label"
    assert "Get-ForkMasterTip -RepoRoot $RepoRoot" in text   # r5 ADV-A1: exact-ref read, not a revision lookup
    assert "show-ref --verify --hash refs/remotes/fork/master" in text
    start = text.index("$pick = Select-MergeGroupJobsRun")
    block = text[text.index("$tipSha = ''"):start]
    assert "catch" in block and "gh " not in block and "gh api" not in block, "tip read must be local and non-throwing"
    assert re.search(r"(?m)^\s*\} catch \{\s*\n\s*\$ghRows \+= .*\(job graph\)", text), "the export's own try/catch shape is gone"


# --- r3 (sol B1 / adversary ADV-A1): "newer" is STRICTLY greater createdAt, never array position ----------
# Rows that share the selected run's createdAt are not newer. Sorting ties and slicing by position used to
# count every off-tip row that happened to sort ahead of the selected one.

MGRS_TS = "2026-10-31T17:00:00Z"


def test_equal_created_at_off_tip_rows_are_not_counted_as_newer_runs(tmp_path):
    """sol's two-row repro: the off-tip row (id 2) sorts first but carries the SAME createdAt."""
    rows = [
        _mgrs_row(2, MGRS_TS, MGRS_OTHER, "success"),
        _mgrs_row(1, MGRS_TS, MGRS_TIP, "success"),
    ]
    picked = _mgrs_select(tmp_path, rows, MGRS_TIP)
    assert picked["id"] == 1, picked
    assert "newer completed run" not in picked["label"], picked
    assert picked == {"id": 1, "label": MGRS_LABEL_LANDED}, picked


def test_a_seventeen_row_equal_timestamp_sample_counts_zero_newer_runs(tmp_path):
    """sol's 17-row case: ids 17..1 all at one createdAt, all success, id 16 is at the tip, the rest off it."""
    rows = [_mgrs_row(i, MGRS_TS, MGRS_TIP if i == 16 else MGRS_OTHER, "success") for i in range(17, 0, -1)]
    picked = _mgrs_select(tmp_path, rows, MGRS_TIP)
    assert picked["id"] == 16, picked
    assert "newer completed run" not in picked["label"], picked
    assert picked["label"] == MGRS_LABEL_LANDED, picked


def test_only_the_strictly_newer_off_tip_run_is_counted_among_equal_timestamp_rows(tmp_path):
    rows = [
        _mgrs_row(5, "2026-10-31T18:00:00Z", MGRS_EJECTED, "failure"),   # strictly newer, off tip: counted
        _mgrs_row(4, MGRS_TS, MGRS_OTHER, "success"),                    # equal createdAt, off tip: not counted
        _mgrs_row(3, MGRS_TS, MGRS_OTHER, "failure"),                    # equal createdAt, off tip: not counted
        _mgrs_row(2, MGRS_TS, MGRS_TIP, "success"),                      # selected
        _mgrs_row(1, "2026-10-31T16:00:00Z", MGRS_OTHER, "success"),     # older: not counted
    ]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 2, "label": MGRS_LABEL_LANDED + _mgrs_newer(1)}


def test_a_row_whose_created_at_does_not_parse_is_not_counted_as_newer(tmp_path):
    rows = [
        _mgrs_row(3, "not-a-timestamp", MGRS_OTHER, "success"),
        _mgrs_row(2, MGRS_TS, MGRS_TIP, "success"),
    ]
    picked = _mgrs_select(tmp_path, rows, MGRS_TIP)
    assert picked["id"] == 2, picked
    assert "newer completed run" not in picked["label"], picked


def test_the_newer_count_in_the_selector_has_no_positional_slice():
    text = WORKSTREAM.read_text(encoding="utf-8")
    start = text.index("function Select-MergeGroupJobsRun")
    body = text[start:text.index("function Get-Prop", start)]
    assert "IndexOf" not in body and "[0..(" not in body, "the newer count is positional again"


# --- r2 (adversary A1): the master tip is read by FULL refname, never the bare "fork/master" ---------------
# A same-named lightweight tag refs/tags/fork/master outranks refs/remotes/fork/master for the bare name, so
# `git rev-parse fork/master` can return a tag target while the remote-tracking tip is somewhere else. The
# expression is lifted out of each shipped script and run over a REAL throwaway repo.

MGRS_TIP_READERS = (
    (WORKSTREAM, 2),
    (ROOT / "tools" / "coordination" / "Export-PrReviewEvidence.ps1", 1),
)


def _mgrs_tip_read_expressions(path):
    text = path.read_text(encoding="utf-8")
    return [m for m in re.findall(r"& git -C \$RepoRoot (?:rev-parse|show-ref) [^\r\n]*?\| Select-Object -First 1", text) if "fork/master" in m]


def _mgrs_run_tip_expr(tmp_path, repo, expr):
    harness = tmp_path / "mgrs-tip-harness.ps1"
    harness.write_text(
        "$ErrorActionPreference='Stop'\n$RepoRoot='" + str(repo).replace("'", "''") + "'\n"
        "$v = (" + expr + ")\nif ($null -eq $v) { '' } else { [string]$v }\n", encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True)
    assert out.returncode == 0, out.stdout + out.stderr
    return out.stdout.strip()


def test_the_fork_master_tip_read_ignores_a_same_named_tag(tmp_path):
    repo = tmp_path / "repo"
    repo.mkdir()
    init_repo(repo)
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    (repo / "f.txt").write_text("1", encoding="utf-8")
    git(repo, "add", "f.txt")
    git(repo, "commit", "-q", "-m", "one")
    remote_tip = git(repo, "rev-parse", "HEAD")
    (repo / "f.txt").write_text("2", encoding="utf-8")
    git(repo, "commit", "-q", "-am", "two")
    tag_target = git(repo, "rev-parse", "HEAD")
    assert remote_tip != tag_target
    git(repo, "tag", "fork/master", tag_target)   # lightweight tag named like the remote-tracking branch
    git(repo, "update-ref", "refs/remotes/fork/master", remote_tip)
    for path, expected in MGRS_TIP_READERS:
        exprs = _mgrs_tip_read_expressions(path)
        assert len(exprs) == expected, (path.name, exprs)
        for expr in exprs:
            assert _mgrs_run_tip_expr(tmp_path, repo, expr) == remote_tip, (path.name, expr)
    # with no remote-tracking ref at all the read must be EMPTY, never the tag target
    git(repo, "update-ref", "-d", "refs/remotes/fork/master")
    for path, _ in MGRS_TIP_READERS:
        for expr in _mgrs_tip_read_expressions(path):
            assert _mgrs_run_tip_expr(tmp_path, repo, expr) == "", (path.name, expr)


def test_the_fork_master_tip_reads_use_the_full_refname_in_source():
    for path, _ in MGRS_TIP_READERS:
        text = path.read_text(encoding="utf-8")
        assert "rev-parse fork/master" not in text, path.name
        assert "show-ref --verify --hash refs/remotes/fork/master" in text, path.name   # r5 ADV-A1: exact ref
        assert "refs/remotes/fork/master^{commit}" not in text, path.name
    # r3 (G1): the merge-target and driver-ref sites and the currency guard default carry the full refname too
    for label, ref in _g1_ref_sites():
        assert ref == "refs/remotes/fork/master", (label, ref)
    guard = (ROOT / "tools" / "coordination" / "assert-script-currency.ps1").read_text(encoding="utf-8")
    assert "[string]$Ref = 'refs/remotes/fork/master'" in guard


# --- r3 (Grok G1, hub ACK 6548301889): every consumer of the fork/master TIP gets the FULL refname --------
# Same-named tag refs/tags/fork/master outranks refs/remotes/fork/master for the bare name, so a merge-base
# --is-ancestor test or a `reset --hard` against the bare name follows the TAG. The ref string is lifted out of
# each shipped script and then handed to real git in a throwaway repo.

COORD = ROOT / "tools" / "coordination"
RETIRE = COORD / "Retire-LaneWorktree.ps1"
LOOP = COORD / "Invoke-WorkstreamLoop.ps1"
FULL_FORK_MASTER = "refs/remotes/fork/master"


def _g1_ref_sites():
    """(label, ref string) for each consumer, read from source."""
    ws = WORKSTREAM.read_text(encoding="utf-8")
    ret = RETIRE.read_text(encoding="utf-8")
    loop = LOOP.read_text(encoding="utf-8")
    m_ws = re.search(r"Invoke-RetireLaneWorktree -WorkDir \$WorkDirToCheck -MergeTarget '([^']+)'", ws)
    sweep = ret[ret.index("function Invoke-SweepMergedLaneWorktrees"):]
    m_sw = re.search(r"\[string\]\$MergeTarget = '([^']+)'", sweep)
    m_lp = re.search(r"(?m)^\$TargetRef\s*=\s*'([^']+)'", loop)
    guard = (COORD / "Test-ProductRatioGuard.ps1").read_text(encoding="utf-8")
    m_rg = re.search(r"\[string\]\$SourceRef = '([^']+)'", guard)
    assert m_ws and m_sw and m_lp and m_rg, (bool(m_ws), bool(m_sw), bool(m_lp), bool(m_rg))
    return [
        ("Invoke-Workstream -MergeTarget", m_ws.group(1)),
        ("Retire sweep default MergeTarget", m_sw.group(1)),
        ("Invoke-WorkstreamLoop TargetRef", m_lp.group(1)),
        ("Test-ProductRatioGuard SourceRef default", m_rg.group(1)),
    ]


def test_the_merge_target_and_driver_ref_sites_use_the_full_refname_in_source():
    for label, ref in _g1_ref_sites():
        assert ref == FULL_FORK_MASTER, (label, ref)
    ws = WORKSTREAM.read_text(encoding="utf-8")
    # the comment that promises "the ref baseSha was resolved from" is true again
    comment_to_call = ws[ws.index("# MergeTarget is the ref baseSha was resolved from"):ws.index("$disp = Invoke-RetireLaneWorktree")]
    assert "refs/remotes/fork/master" in comment_to_call


def _g1_tag_collision_repo(tmp_path):
    repo = tmp_path / "g1repo"
    repo.mkdir()
    init_repo(repo)
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    (repo / "f.txt").write_text("1", encoding="utf-8")
    git(repo, "add", "f.txt")
    git(repo, "commit", "-q", "-m", "R")
    remote_sha = git(repo, "rev-parse", "HEAD")
    (repo / "f.txt").write_text("2", encoding="utf-8")
    git(repo, "commit", "-q", "-am", "T")
    tag_sha = git(repo, "rev-parse", "HEAD")
    git(repo, "tag", "fork/master", tag_sha)                       # lightweight tag shadowing the bare name
    git(repo, "update-ref", "refs/remotes/fork/master", remote_sha)
    return repo, remote_sha, tag_sha


def test_the_merge_target_and_driver_ref_follow_the_remote_tracking_ref_not_a_same_named_tag(tmp_path):
    repo, remote_sha, tag_sha = _g1_tag_collision_repo(tmp_path)
    # the throwaway repo really is ambiguous for the bare name (the fixture would pass vacuously otherwise)
    bare = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "fork/master^{commit}"],
                          capture_output=True, text=True, check=True).stdout.strip()
    assert bare == tag_sha
    for label, ref in _g1_ref_sites():
        # Retire-LaneWorktree's gate: `merge-base --is-ancestor <head> <MergeTarget>`. The tag commit T is NOT
        # an ancestor of the remote-tracking tip R (exit 1); followed through the tag it would read as merged (exit 0).
        anc = subprocess.run(["git", "-C", str(repo), "merge-base", "--is-ancestor", tag_sha, ref],
                             capture_output=True, text=True)
        assert anc.returncode == 1, (label, ref, anc.returncode, anc.stderr)
        # The loop driver's `worktree add --detach` / `reset --hard` target resolves to the remote-tracking commit.
        res = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", ref + "^{commit}"],
                             capture_output=True, text=True)
        assert res.returncode == 0 and res.stdout.strip() == remote_sha, (label, ref, res.stdout, res.stderr)


def test_the_loop_driver_reset_hard_follows_the_remote_tracking_ref_in_a_throwaway_worktree(tmp_path):
    """`git worktree add --detach <path> <TargetRef>` then `reset --hard <TargetRef>` with the ref lifted from
    Invoke-WorkstreamLoop.ps1, run only inside a temp repo (never the real board)."""
    repo, remote_sha, tag_sha = _g1_tag_collision_repo(tmp_path)
    ref = dict(_g1_ref_sites())["Invoke-WorkstreamLoop TargetRef"]
    drv = tmp_path / "driver"
    git(repo, "worktree", "add", "--detach", str(drv), ref)
    assert git(drv, "rev-parse", "HEAD") == remote_sha
    git(drv, "reset", "--hard", tag_sha, "--quiet")           # move it away from the target
    assert git(drv, "rev-parse", "HEAD") == tag_sha
    git(drv, "reset", "--hard", ref, "--quiet")
    assert git(drv, "rev-parse", "HEAD") == remote_sha


# --- r4 (Grok G3, hub ACK 6549076936): the product-ratio guard resolves the FULL refname by default ---------
# Test-ProductRatioGuard.ps1 defaulted $SourceRef to the bare 'fork/master' and ran `git rev-parse --verify
# "$SourceRef^{commit}"`; Invoke-Workstream calls it without -SourceRef, so a same-named tag
# refs/tags/fork/master supplied the guard's sourceSha. The default is lifted from source and the real guard is run
# over a throwaway repo with the tag collision.

RATIO_GUARD = COORD / "Test-ProductRatioGuard.ps1"


def test_the_ratio_guard_default_source_ref_is_the_full_refname_in_source():
    text = RATIO_GUARD.read_text(encoding="utf-8")
    m = re.search(r"\[string\]\$SourceRef = '([^']+)'", text)
    assert m, "SourceRef default not found"
    assert m.group(1) == FULL_FORK_MASTER, m.group(1)
    # the resolve line still goes through the (now full-refname) parameter, never a re-spelled bare name
    assert 'rev-parse --verify --quiet --end-of-options "$revision^{commit}"' in text   # r7: one resolve of the captured SHA (or of a revision expression), never the name twice


def test_the_ratio_guard_resolves_the_remote_tracking_tip_not_a_same_named_tag(tmp_path):
    repo, remote_sha, tag_sha = _g1_tag_collision_repo(tmp_path)
    out = subprocess.run(
        ["pwsh", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(RATIO_GUARD),
         "-RepoRoot", str(repo), "-AsOfEpoch", "1893456000"],
        text=True, capture_output=True)
    lines = [ln for ln in out.stdout.splitlines() if ln.strip()]
    assert len(lines) == 1, (out.returncode, out.stdout, out.stderr)
    doc = json.loads(lines[0])
    assert doc["errorCode"] in ("", None) or doc["sourceSha"], doc
    assert doc["sourceSha"] == remote_sha, (doc["sourceRef"], doc["sourceSha"], remote_sha, tag_sha)
    assert doc["sourceRef"] == FULL_FORK_MASTER


# --- r5 (hub ACK 6549274873; Dot 6b0ec449; ADV-A1 / ADV-A2) -----------------------------------------------
# ADV-A1: `git rev-parse --verify refs/remotes/fork/master^{commit}` is a REVISION lookup. With the ref ABSENT, git's
# dwim rules go on to try refs/tags/<name>, so a tag named refs/tags/refs/remotes/fork/master supplied a valid but
# false tip. Every full-refname site now checks the EXACT ref (`show-ref --verify`) first.
# ADV-A2: Select-MergeGroupJobsRun sorted createdAt as text; '...18:00:00+02:00' (16:00Z) sorted ahead of '...17:00:00Z'.

R5_ABSENT_REF_TAG = "refs/tags/refs/remotes/fork/master"


def _r5_tag_only_repo(tmp_path):
    """A real repo with NO refs/remotes/fork/master and the tag refs/tags/refs/remotes/fork/master at commit T."""
    repo = tmp_path / "r5repo"
    repo.mkdir()
    init_repo(repo)
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    (repo / "f.txt").write_text("1", encoding="utf-8")
    git(repo, "add", "f.txt")
    git(repo, "commit", "-q", "-m", "T")
    tag_sha = git(repo, "rev-parse", "HEAD")
    git(repo, "update-ref", R5_ABSENT_REF_TAG, tag_sha)
    # the fixture is only meaningful if the OLD revision lookup really returns the tag's commit
    old = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", "refs/remotes/fork/master^{commit}"],
                         capture_output=True, text=True)
    assert old.stdout.strip() == tag_sha, (old.stdout, old.stderr)
    assert subprocess.run(["git", "-C", str(repo), "show-ref", "--verify", "--quiet", "refs/remotes/fork/master"]).returncode != 0
    return repo, tag_sha


def test_r5_the_tip_reads_do_not_take_a_tag_named_like_the_absent_full_refname(tmp_path):
    repo, tag_sha = _r5_tag_only_repo(tmp_path)
    for path, expected in MGRS_TIP_READERS:
        exprs = _mgrs_tip_read_expressions(path)
        assert len(exprs) == expected, (path.name, exprs)
        for expr in exprs:
            assert _mgrs_run_tip_expr(tmp_path, repo, expr) == "", (path.name, expr)


def _r5_ps_str(value):
    return "'" + str(value).replace("'", "''") + "'"


def _r5_select_with_repo(tmp_path, repo, rows):
    """Real Get-ForkMasterTip over a real repo feeding the real selector; rows are built in PowerShell with STRING createdAt."""
    tip_fn = _extract_ps_function(tmp_path, WORKSTREAM, "Get-ForkMasterTip")
    sel_fn = _extract_ps_function(tmp_path, WORKSTREAM, "Select-MergeGroupJobsRun")
    lines = ["$ErrorActionPreference='Stop'", tip_fn, sel_fn, "$rows=@()"]
    for r in rows:
        lines.append("$rows += [pscustomobject]@{ databaseId=%d; createdAt=%s; headSha=%s; conclusion=%s }"
                     % (r[0], _r5_ps_str(r[1]), _r5_ps_str(r[2]), _r5_ps_str(r[3])))
    lines += [
        "$tip = Get-ForkMasterTip -RepoRoot " + _r5_ps_str(repo),
        "$pick = Select-MergeGroupJobsRun -Runs $rows -MasterSha $tip.Sha -TipReason $tip.Reason",
        "[pscustomobject]@{ tip = $tip.Sha; id = $pick.Run.databaseId; label = $pick.Label } | ConvertTo-Json -Compress",
    ]
    harness = tmp_path / "r5-harness.ps1"
    harness.write_text("\n".join(lines) + "\n", encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True)
    assert out.returncode == 0, out.stdout + out.stderr
    return json.loads(out.stdout.strip().splitlines()[-1])


R5_REASON = "tip-ref-missing: refs/remotes/fork/master"


def test_r5_a_missing_tip_ref_reads_empty_and_the_label_names_the_typed_reason(tmp_path):
    repo, tag_sha = _r5_tag_only_repo(tmp_path)
    rows = [
        (3, "2026-10-31T17:00:00Z", MGRS_OTHER, "failure"),
        (2, "2026-10-31T16:00:00Z", tag_sha, "failure"),   # would be 'landed' if the tag supplied the tip
    ]
    got = _r5_select_with_repo(tmp_path, repo, rows)
    assert got["tip"] == "", got
    assert got["id"] == 3, got                                   # falls through to choice (c)
    assert got["label"] == MGRS_LABEL_NEWEST + "; " + R5_REASON, got
    # choice (b) carries the reason too
    rows[0] = (3, "2026-10-31T17:00:00Z", MGRS_OTHER, "success")
    got = _r5_select_with_repo(tmp_path, repo, rows)
    assert got["label"] == MGRS_LABEL_SUCCESS + "; " + R5_REASON, got


def test_r5_a_present_tip_ref_reads_its_sha_and_carries_no_reason(tmp_path):
    repo, tag_sha = _r5_tag_only_repo(tmp_path)
    git(repo, "update-ref", "refs/remotes/fork/master", tag_sha)
    got = _r5_select_with_repo(tmp_path, repo, [(2, "2026-10-31T16:00:00Z", tag_sha, "success")])
    assert got["tip"] == tag_sha and got["id"] == 2, got
    assert got["label"] == MGRS_LABEL_LANDED, got


def test_r5_the_ratio_guard_does_not_resolve_an_absent_full_refname_through_a_tag(tmp_path):
    repo, tag_sha = _r5_tag_only_repo(tmp_path)
    out = subprocess.run(
        ["pwsh", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(RATIO_GUARD),
         "-RepoRoot", str(repo), "-AsOfEpoch", "1893456000"],
        text=True, capture_output=True)
    lines = [ln for ln in out.stdout.splitlines() if ln.strip()]
    assert len(lines) == 1, (out.returncode, out.stdout, out.stderr)
    doc = json.loads(lines[0])
    assert doc["sourceSha"] in ("", None), doc["sourceSha"]
    assert doc["errorCode"] == "ERROR_REF_UNRESOLVED", doc["errorCode"]
    assert doc["sourceRef"] == FULL_FORK_MASTER


def test_r5_the_script_currency_guard_does_not_resolve_an_absent_full_refname_through_a_tag(tmp_path):
    repo, tag_sha = _r5_tag_only_repo(tmp_path)
    script = repo / "x.ps1"
    script.write_text("'x'\n", encoding="utf-8")
    git(repo, "add", "x.ps1")
    git(repo, "commit", "-q", "-m", "x")
    git(repo, "update-ref", R5_ABSENT_REF_TAG, git(repo, "rev-parse", "HEAD"))
    guard = COORD / "assert-script-currency.ps1"
    out = subprocess.run(
        ["pwsh", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(guard),
         "-ScriptPath", str(script), "-PassThru"],
        text=True, capture_output=True, env={**os.environ, "MLV_ALLOW_STALE_TOOLS": ""})
    assert out.returncode == 0, out.stdout + out.stderr
    assert "unknown" in out.stdout and "does not exist" in out.stdout, out.stdout


def test_r5_the_loop_and_retire_sites_check_the_exact_ref_before_following_it():
    loop = LOOP.read_text(encoding="utf-8")
    # r6: the exact-ref check IS the read (show-ref --verify --hash), and the captured SHA is what the next call takes
    assert loop.count("show-ref --verify --hash $TargetRef") == 2, "worktree add and reset --hard both need the exact-ref read"
    assert loop.index("show-ref --verify --hash $TargetRef") < loop.index("worktree add --detach $DriverRoot $tipSha")
    assert loop.rindex("show-ref --verify --hash $TargetRef") < loop.index("reset --hard $tipSha")
    ret = RETIRE.read_text(encoding="utf-8")
    guard = ret.index("show-ref --verify --hash $mergeBase")
    assert guard < ret.index("merge-base --is-ancestor $d.head $mergeRev")
    assert "merge target ref missing" in ret


def _r5_select_strings(tmp_path, rows, tip=MGRS_TIP):
    sel_fn = _extract_ps_function(tmp_path, WORKSTREAM, "Select-MergeGroupJobsRun")
    lines = ["$ErrorActionPreference='Stop'", sel_fn, "$rows=@()"]
    for r in rows:
        lines.append("$rows += [pscustomobject]@{ databaseId=%d; createdAt=%s; headSha=%s; conclusion=%s }"
                     % (r[0], _r5_ps_str(r[1]), _r5_ps_str(r[2]), _r5_ps_str(r[3])))
        lines.append("if ($rows[-1].createdAt -isnot [string]) { throw 'createdAt must stay a string' }")
    lines += ["$pick = Select-MergeGroupJobsRun -Runs $rows -MasterSha " + _r5_ps_str(tip),
              "[pscustomobject]@{ id = $pick.Run.databaseId; label = $pick.Label } | ConvertTo-Json -Compress"]
    harness = tmp_path / "r5-strings.ps1"
    harness.write_text("\n".join(lines) + "\n", encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True)
    assert out.returncode == 0, out.stdout + out.stderr
    return json.loads(out.stdout.strip().splitlines()[-1])


def test_r5_created_at_is_sorted_as_a_parsed_utc_instant_not_as_text(tmp_path):
    """Both runs are off-tip failures, so choice (c) decides. '18:00:00+02:00' is 16:00Z (OLDER); text order puts it first."""
    rows = [
        (1, "2026-10-31T18:00:00+02:00", MGRS_OTHER, "failure"),   # 16:00Z
        (2, "2026-10-31T17:00:00Z", MGRS_OTHER, "failure"),        # 17:00Z, newer
    ]
    got = _r5_select_strings(tmp_path, rows)
    assert got == {"id": 2, "label": MGRS_LABEL_NEWEST}, got
    got = _r5_select_strings(tmp_path, list(reversed(rows)))
    assert got["id"] == 2, got


def test_r5_an_unparsable_created_at_sorts_last_and_is_never_picked_over_a_parsable_one(tmp_path):
    rows = [
        (9, "not-a-timestamp", MGRS_OTHER, "failure"),
        (1, "2026-10-31T10:00:00Z", MGRS_OTHER, "failure"),
    ]
    assert _r5_select_strings(tmp_path, rows)["id"] == 1
    assert _r5_select_strings(tmp_path, list(reversed(rows)))["id"] == 1


def test_r5_the_selector_sort_uses_the_parsed_instant_in_source():
    text = WORKSTREAM.read_text(encoding="utf-8")
    body = text[text.index("function Select-MergeGroupJobsRun"):text.index("function Get-ForkMasterTip")]
    assert "Sort-Object -Property createdAt" not in body, "the sort is by createdAt text again"
    assert "Sort-Object -Property @(" in body and "Descending = $true" in body   # r6: validity key, then the parsed instant


# --- r6 (sol r5 on 4b07d561: B1 exact-ref TOCTOU, B2 offset-free createdAt, B3 invalid ties a valid minimum) --------
# B1: `show-ref --verify` followed by a SEPARATE revision lookup of the same name is check-then-use. If the exact ref
# disappears between the two calls, git's dwim rules resolve refs/tags/refs/remotes/fork/master instead. The fix reads
# the SHA ONCE (`show-ref --verify --hash <full refname>`) and uses that captured SHA for every later step. The race is
# reproduced deterministically: a `git` / `git.exe` FUNCTION in the harness wraps the real git and, right after the
# first successful `show-ref --verify refs/remotes/fork/master`, deletes that ref (once). It is run in-process around the
# real script / function, so the shipped code is what races.

R6_REF = "refs/remotes/fork/master"
R6_SHADOW_TAG = "refs/tags/refs/remotes/fork/master"
R6_RACE_SHIM = r"""
$global:R6RealGit = (Get-Command git.exe -CommandType Application | Select-Object -First 1).Source
$global:R6RaceRepo = '__REPO__'
$global:R6RaceFired = $false
function Invoke-R6RaceGit {
    $a = @($args)
    $out = & $global:R6RealGit @a
    $code = $LASTEXITCODE
    if (-not $global:R6RaceFired -and $code -eq 0 -and ($a -contains 'show-ref') -and ($a -contains '--verify') -and ($a -contains 'refs/remotes/fork/master')) {
        $global:R6RaceFired = $true
        & $global:R6RealGit -C $global:R6RaceRepo update-ref -d refs/remotes/fork/master | Out-Null
    }
    $global:LASTEXITCODE = $code
    $out
}
function git { Invoke-R6RaceGit @args }
function git.exe { Invoke-R6RaceGit @args }
"""


def _r6_race_repo(tmp_path):
    """Commit A holds x.ps1 = 'a' and is refs/remotes/fork/master; commit B (child of A, x.ps1 = 'b') is the shadow tag
    refs/tags/refs/remotes/fork/master and also refs/remotes/other/x. Returns (repo, A, B)."""
    repo = tmp_path / "r6race"
    repo.mkdir()
    init_repo(repo)
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    (repo / "x.ps1").write_text("'a'\n", encoding="utf-8")
    git(repo, "add", "x.ps1")
    git(repo, "commit", "-q", "-m", "A")
    sha_a = git(repo, "rev-parse", "HEAD")
    (repo / "x.ps1").write_text("'b'\n", encoding="utf-8")
    git(repo, "commit", "-q", "-am", "B")
    sha_b = git(repo, "rev-parse", "HEAD")
    git(repo, "update-ref", R6_REF, sha_a)
    git(repo, "update-ref", R6_SHADOW_TAG, sha_b)
    git(repo, "update-ref", "refs/remotes/other/x", sha_b)
    return repo, sha_a, sha_b


def _r6_shim(repo):
    return R6_RACE_SHIM.replace("__REPO__", str(repo).replace("'", "''"))


def _r6_run(tmp_path, repo, body, name="r6-race.ps1", env=None):
    harness = tmp_path / name
    harness.write_text("$ErrorActionPreference='Continue'\n" + _r6_shim(repo) + "\n" + body + "\n", encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True,
                         env=env)
    assert out.returncode == 0, out.stdout + out.stderr
    return out.stdout


def _r6_last_json(stdout):
    return json.loads([ln for ln in stdout.splitlines() if ln.strip()][-1])


def test_r6_b1_the_race_fixture_really_flips_the_old_revision_lookup(tmp_path):
    """The fixture is only meaningful if, once the exact ref is gone, a revision lookup lands on the shadow tag."""
    repo, sha_a, sha_b = _r6_race_repo(tmp_path)
    git(repo, "update-ref", "-d", R6_REF)
    old = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", R6_REF + "^{commit}"], capture_output=True, text=True)
    assert old.stdout.strip() == sha_b, (old.stdout, old.stderr)


def _r6_loop_sync(tmp_path, repo, driver_exists):
    fn = _extract_ps_function(tmp_path, LOOP, "Sync-DriverWorktree")
    driver = tmp_path / "r6driver"
    if driver_exists:
        git(repo, "worktree", "add", "--detach", str(driver), R6_REF)
    body = (
        "$RepoRoot='" + str(repo).replace("'", "''") + "'\n$DriverRoot='" + str(driver).replace("'", "''") + "'\n"
        "$TargetRef='refs/remotes/fork/master'\n"
        "function Invoke-GitFetchFork { [pscustomobject]@{ Ok = $true; ExitCode = 0; Attempts = 1 } }\n"
        "function Disable-DriverFsmonitor { }\n" + fn + "\n"
        "$r = Sync-DriverWorktree\n"
        "$head = (& $global:R6RealGit -C $DriverRoot rev-parse HEAD)\n"
        "[pscustomobject]@{ ret = [string]$r; head = [string]$head; fired = $global:R6RaceFired } | ConvertTo-Json -Compress\n")
    return _r6_last_json(_r6_run(tmp_path, repo, body, "r6-loop.ps1"))


@pytest.mark.parametrize("driver_exists", [True, False], ids=["reset-hard-branch", "worktree-add-branch"])
def test_r6_b1_the_loop_driver_uses_the_captured_sha_when_the_exact_ref_vanishes_after_the_check(tmp_path, driver_exists):
    repo, sha_a, sha_b = _r6_race_repo(tmp_path)
    got = _r6_loop_sync(tmp_path, repo, driver_exists)
    assert got["fired"] is True, got
    # captured A - never the shadow tag's commit B
    assert got["head"] != sha_b, got
    assert got["head"] == sha_a and got["ret"] == "", got


def test_r6_b1_the_ratio_guard_reads_the_captured_sha_when_the_exact_ref_vanishes_after_the_check(tmp_path):
    repo, sha_a, sha_b = _r6_race_repo(tmp_path)
    body = "& '" + str(RATIO_GUARD).replace("'", "''") + "' -RepoRoot '" + str(repo).replace("'", "''") + "' -AsOfEpoch 1893456000\n"
    doc = _r6_last_json(_r6_run(tmp_path, repo, body, "r6-ratio.ps1"))
    assert doc["sourceSha"] != sha_b, doc
    assert doc["sourceSha"] == sha_a, doc


def test_r6_b1_the_currency_guard_compares_against_the_captured_sha_when_the_exact_ref_vanishes_after_the_check(tmp_path):
    repo, sha_a, sha_b = _r6_race_repo(tmp_path)
    script = repo / "x.ps1"
    script.write_text("'a'\n", encoding="utf-8")        # the disk copy equals A's blob, NOT the shadow tag's
    guard = COORD / "assert-script-currency.ps1"
    body = ("try { $res = & '" + str(guard).replace("'", "''") + "' -ScriptPath '" + str(script).replace("'", "''") + "' -PassThru } catch { }\n"
            "if ($null -eq $res) { [pscustomobject]@{ status = 'threw-stale' } | ConvertTo-Json -Compress } else { @($res)[0] | ConvertTo-Json -Compress }\n")
    doc = _r6_last_json(_r6_run(tmp_path, repo, body, "r6-currency.ps1", env={**os.environ, "MLV_ALLOW_STALE_TOOLS": ""}))
    assert doc["status"] == "current", doc


def test_r6_b1_the_retire_merge_gate_uses_the_captured_sha_when_the_exact_ref_vanishes_after_the_check(tmp_path):
    repo, sha_a, sha_b = _r6_race_repo(tmp_path)
    wt = tmp_path / "r6wt"
    git(repo, "worktree", "add", "--detach", str(wt), sha_b)
    body = (". '" + str(RETIRE).replace("'", "''") + "'\n"
            "$snap = [pscustomobject]@{ Procs = @(); SelfPids = @($PID) }\n"
            "$d = Invoke-RetireLaneWorktree -WorkDir '" + str(wt).replace("'", "''") + "' -MergeTarget 'refs/remotes/fork/master' -ProcessSnapshot $snap\n"
            "[pscustomobject]@{ action = [string]$d.action; reason = [string]$d.reason; fired = $global:R6RaceFired } | ConvertTo-Json -Compress\n")
    doc = _r6_last_json(_r6_run(tmp_path, repo, body, "r6-retire.ps1"))
    assert doc["fired"] is True, doc
    # B is NOT an ancestor of A: judged against the captured A the worktree is unmerged and kept. Judged through the
    # shadow tag (B is its own ancestor) it would read as merged.
    assert doc["action"] == "kept" and doc["reason"].startswith("unmerged"), doc


def test_r6_b1_no_site_resolves_the_exact_refname_again_after_reading_it_in_source():
    """One captured SHA per site: show-ref --verify --hash, then the SHA - never `<refname>^{commit}` / `<refname>:path` / `$TargetRef`."""
    loop = LOOP.read_text(encoding="utf-8")
    assert "show-ref --verify --quiet $TargetRef" not in loop
    assert loop.count("show-ref --verify --hash $TargetRef") == 2
    assert "worktree add --detach $DriverRoot $TargetRef" not in loop and "reset --hard $TargetRef" not in loop
    ratio = RATIO_GUARD.read_text(encoding="utf-8")
    assert "show-ref --verify --quiet $SourceRef" not in ratio and 'rev-parse --verify "$SourceRef^{commit}"' not in ratio
    assert "show-ref --verify --hash $refBase" in ratio
    cur = (COORD / "assert-script-currency.ps1").read_text(encoding="utf-8")
    assert "show-ref --verify --quiet $Ref" not in cur and 'rev-parse --verify --quiet "$Ref^{commit}"' not in cur
    assert 'cat-file -e "${Ref}:${rel}"' not in cur and 'rev-parse "${Ref}:${rel}"' not in cur
    assert "show-ref --verify --hash $refBase" in cur
    ret = RETIRE.read_text(encoding="utf-8")
    assert "show-ref --verify --quiet $MergeTarget" not in ret and "merge-base --is-ancestor $d.head $MergeTarget" not in ret
    assert "show-ref --verify --hash $mergeBase" in ret


# r8 (Grok G6/G4): the r6 B2 tests used to depend on the HOST zone (r7: TZ=America/Chicago off Windows, the Windows host zone
# as-is) and SKIPPED on the hosted Windows runner (UTC, TZ ignored), so a B2 regression could not go RED in CI. The zone is
# now INJECTED. The production selector text is extracted, and its single `$v.ToUniversalTime()` is replaced by a test-only
# wrapper that converts an Unspecified-kind [datetime] as a host in the injected zone would ([TimeZoneInfo]::ConvertTimeToUtc
# with a custom zone) and leaves every other Kind to the real ToUniversalTime. The source-pin test below proves the text
# the wrapper substitutes is the shipped text. Production is GREEN (its Unspecified branch never reaches the wrapper);
# the "pre-B2" variant is the SAME text with that branch removed, so it converts through the injected zone and goes RED.
# G4: the zone/input pair must DISCRIMINATE. With a POSITIVE offset local 16:00 is still older than 17:00Z, so the pre-B2
# ordering equals the UTC ordering and the test could pass on old code. A NEGATIVE offset (-05:00: 16:00 local = 21:00Z)
# flips the order; every test asserts that flip on the pre-B2 variant BEFORE it asserts the production result.
R8_ZONE_HOURS = -5
R8_ZONE_FN = r"""
$script:TestZone = [TimeZoneInfo]::CreateCustomTimeZone('Test-Zone', [TimeSpan]::FromHours(__HOURS__), 'Test-Zone', 'Test-Zone')
function ConvertTo-UtcInTestZone($v) {
    if ($v.Kind -eq [System.DateTimeKind]::Unspecified) { return [TimeZoneInfo]::ConvertTimeToUtc($v, $script:TestZone) }
    return $v.ToUniversalTime()
}
"""
R8_UNSPEC_BRANCH = re.compile(r"(?m)^[ \t]*if \(\$v\.Kind -eq \[System\.DateTimeKind\]::Unspecified\) \{ return \[datetime\]::SpecifyKind\(\$v, \[System\.DateTimeKind\]::Utc\) \}\r?\n")


def _r8_selector(tmp_path, pre_b2, hours=R8_ZONE_HOURS):
    fn = _extract_ps_function(tmp_path, WORKSTREAM, "Select-MergeGroupJobsRun")
    # the seam text is pinned by test_r8_g6_the_zone_injection_wrapper_substitutes_the_shipped_text; the branch is deliberately
    # NOT asserted here, so removing it from production fails these tests on BEHAVIOUR (the zone shift), not on a pin.
    assert fn.count("$v.ToUniversalTime()") >= 1, "the production conversion text moved: re-pin the zone-injection wrapper"
    if pre_b2:
        fn = R8_UNSPEC_BRANCH.sub("", fn)
    return R8_ZONE_FN.replace("__HOURS__", str(hours)) + fn.replace("$v.ToUniversalTime()", "(ConvertTo-UtcInTestZone $v)")


def _r8_pick(tmp_path, selector, setup, name, tail="(Select-MergeGroupJobsRun -Runs $rows -MasterSha '').Run.databaseId\n"):
    harness = tmp_path / name
    harness.write_text("$ErrorActionPreference='Stop'\n" + selector + "\n" + setup + "\n" + tail, encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True)
    assert out.returncode == 0, out.stdout + out.stderr
    return out.stdout.strip().splitlines()[-1]


def _r8_json_rows_setup(tmp_path, rows):
    rows_file = tmp_path / "r8-rows.json"
    rows_file.write_text(json.dumps(rows), encoding="utf-8")
    return "$rows=@(Get-Content -LiteralPath '" + str(rows_file).replace("'", "''") + "' -Raw | ConvertFrom-Json)\n"


def _r8_require_discriminating(old_pick, utc_pick, hours=R8_ZONE_HOURS):
    """G4: the pre-B2 (zone-interpreted) order and the UTC order must differ, else the pair proves nothing - a stated skip."""
    if old_pick == utc_pick:
        pytest.skip("injected zone %+d h does not discriminate: pre-B2 order == UTC order (id %s); use a negative offset" % (hours, old_pick))
    assert old_pick == "1" and utc_pick == "2", (old_pick, utc_pick)


# B2 / B3 --------------------------------------------------------------------------------------------------
@pytest.mark.parametrize("day", ["2026-10-31", "2026-01-15", "2026-07-15"], ids=["oct", "jan", "jul"])
def test_r6_b2_offset_free_created_at_orders_as_utc_through_the_production_conversion(tmp_path, day):
    """ConvertFrom-Json (the production read, Invoke-Workstream.ps1) turns '2026-10-31T16:00:00' into an Unspecified
    [datetime]; ToUniversalTime used to shift it by the HOST zone (injected -05:00: 16:00 -> 21:00Z, newer than 17:00Z)."""
    rows = [_mgrs_row(1, day + "T16:00:00", MGRS_OTHER, "failure"), _mgrs_row(2, day + "T17:00:00Z", MGRS_OTHER, "failure")]
    for order in (rows, list(reversed(rows))):
        setup = _r8_json_rows_setup(tmp_path, order)
        old = _r8_pick(tmp_path, _r8_selector(tmp_path, True), setup, "r8-b2-old.ps1")
        _r8_require_discriminating(old, "2")                       # the pair discriminates BEFORE the production result is judged
        assert _r8_pick(tmp_path, _r8_selector(tmp_path, False), setup, "r8-b2-new.ps1") == "2", (day, order)


def test_r6_b2_an_unspecified_kind_datetime_is_utc_and_never_local(tmp_path):
    """Unit form: an Unspecified-kind [datetime] 16:00 is 16:00Z, so it is OLDER than 17:00Z in any host zone."""
    setup = (
        "$u = [datetime]::SpecifyKind([datetime]'2026-10-31T16:00:00', [DateTimeKind]::Unspecified)\n"
        "$z = [datetime]::SpecifyKind([datetime]'2026-10-31T17:00:00', [DateTimeKind]::Utc)\n"
        "$rows = @([pscustomobject]@{ databaseId = 1; createdAt = $u; headSha = '" + MGRS_OTHER + "'; conclusion = 'failure' },"
        " [pscustomobject]@{ databaseId = 2; createdAt = $z; headSha = '" + MGRS_OTHER + "'; conclusion = 'failure' })\n")
    old = _r8_pick(tmp_path, _r8_selector(tmp_path, True), setup, "r8-b2u-old.ps1")
    _r8_require_discriminating(old, "2")
    assert _r8_pick(tmp_path, _r8_selector(tmp_path, False), setup, "r8-b2u-new.ps1") == "2"


@pytest.mark.parametrize("hours,discriminates", [(-5, True), (5, False), (0, False)], ids=["minus5", "plus5", "utc"])
def test_r8_g4_only_a_negative_offset_separates_the_pre_b2_order_from_the_utc_order(tmp_path, hours, discriminates):
    """Why the injected zone is -05:00: local 16:00 vs 17:00Z is only reordered by a zone WEST of UTC."""
    setup = (
        "$u = [datetime]::SpecifyKind([datetime]'2026-10-31T16:00:00', [DateTimeKind]::Unspecified)\n"
        "$z = [datetime]::SpecifyKind([datetime]'2026-10-31T17:00:00', [DateTimeKind]::Utc)\n"
        "$rows = @([pscustomobject]@{ databaseId = 1; createdAt = $u; headSha = '" + MGRS_OTHER + "'; conclusion = 'failure' },"
        " [pscustomobject]@{ databaseId = 2; createdAt = $z; headSha = '" + MGRS_OTHER + "'; conclusion = 'failure' })\n")
    old = _r8_pick(tmp_path, _r8_selector(tmp_path, True, hours), setup, "r8-g4-%d.ps1" % hours)
    assert (old == "1") is discriminates, (hours, old)


def test_r6_b2_the_production_read_expression_keeps_created_at_a_string_and_the_selector_orders_it_as_utc(tmp_path):
    """Lift the shipped `$runs = ...` read line out of Invoke-Workstream.ps1 and run it over sol's exact input."""
    text = WORKSTREAM.read_text(encoding="utf-8")
    m = re.search(r"(?m)^\s*(\$runs = if \(\(Get-Command ConvertFrom-Json\)[^\n]*)$", text)
    assert m, "production read line not found"
    raw = json.dumps([_mgrs_row(1, "2026-10-31T16:00:00", MGRS_OTHER, "failure"), _mgrs_row(2, "2026-10-31T17:00:00Z", MGRS_OTHER, "failure")])
    raw_line = "$runsRaw = '" + raw.replace("'", "''") + "'\n"
    # the pre-B2 pair: the plain read (no -DateKind: offset-free text becomes an Unspecified [datetime]) + the pre-B2 selector
    old = _r8_pick(tmp_path, _r8_selector(tmp_path, True), raw_line + "$runs = @($runsRaw | ConvertFrom-Json)\n", "r8-b2p-old.ps1",
                   tail="(Select-MergeGroupJobsRun -Runs $runs -MasterSha '').Run.databaseId\n")
    _r8_require_discriminating(old, "2")
    out = _r8_pick(
        tmp_path, _r8_selector(tmp_path, False), raw_line + m.group(1) + "\n", "r8-b2p-new.ps1",
        tail="$kinds = @($runs | ForEach-Object { $_.createdAt.GetType().Name }) -join ','\n"
             "$hasDateKind = (Get-Command ConvertFrom-Json).Parameters.ContainsKey('DateKind')\n"
             "[pscustomobject]@{ kinds = $kinds; hasDateKind = $hasDateKind; id = (Select-MergeGroupJobsRun -Runs $runs -MasterSha '').Run.databaseId } | ConvertTo-Json -Compress\n")
    doc = json.loads(out)
    assert doc["id"] == 2, doc
    # r7 (Grok G5): the raw string survives the read only where -DateKind exists (pwsh 7.5+); production falls back to the
    # default conversion on older hosts, where the selector's SpecifyKind/UTC pin keeps the order right (id == 2 above).
    if doc["hasDateKind"]:
        assert doc["kinds"] == "String,String", doc
    else:
        assert doc["kinds"] == "DateTime,DateTime", doc


def test_r8_g6_the_zone_injection_wrapper_substitutes_the_shipped_text():
    """Pins the seam the B2 tests evaluate: exactly one ToUniversalTime call and one Unspecified branch in the shipped selector."""
    text = WORKSTREAM.read_text(encoding="utf-8")
    body = text[text.index("function Select-MergeGroupJobsRun"):text.index("function Get-ForkMasterTip")]
    assert body.count("$v.ToUniversalTime()") == 1 and len(R8_UNSPEC_BRANCH.findall(body)) == 1


def test_r6_b2_the_production_read_keeps_created_at_as_the_raw_string_where_the_host_can_and_the_helper_pins_utc():
    text = WORKSTREAM.read_text(encoding="utf-8")
    assert "ConvertFrom-Json -DateKind String" in text
    body = text[text.index("function Select-MergeGroupJobsRun"):text.index("function Get-ForkMasterTip")]
    assert "SpecifyKind" in body and "Unspecified" in body


R6_MIN_VARIANTS = ["0001-01-01T00:00:00Z", "0001-01-01T00:00:00+00:00", "0001-01-01"]


@pytest.mark.parametrize("minimum", R6_MIN_VARIANTS)
def test_r6_b3_an_invalid_created_at_never_ties_a_valid_minimum_timestamp_in_choice_c(tmp_path, minimum):
    rows = [(9, "bad", MGRS_OTHER, "failure"), (1, minimum, MGRS_OTHER, "failure")]
    for order in (rows, list(reversed(rows))):
        assert _r5_select_strings(tmp_path, order, "")["id"] == 1, (minimum, order)


@pytest.mark.parametrize("minimum", R6_MIN_VARIANTS)
def test_r6_b3_an_invalid_created_at_never_ties_a_valid_minimum_timestamp_in_choice_b_and_a(tmp_path, minimum):
    ok = [(9, "bad", MGRS_OTHER, "success"), (1, minimum, MGRS_OTHER, "success")]
    for order in (ok, list(reversed(ok))):
        assert _r5_select_strings(tmp_path, order, "")["id"] == 1, ("b", minimum, order)
    landed = [(9, "bad", MGRS_TIP, "failure"), (1, minimum, MGRS_TIP, "failure")]
    for order in (landed, list(reversed(landed))):
        assert _r5_select_strings(tmp_path, order, MGRS_TIP)["id"] == 1, ("a", minimum, order)


def test_r6_b3_validity_is_a_sort_key_of_its_own_in_source():
    text = WORKSTREAM.read_text(encoding="utf-8")
    body = text[text.index("function Select-MergeGroupJobsRun"):text.index("function Get-ForkMasterTip")]
    assert "[datetime]::MinValue" not in body.replace("[datetimeoffset]::MinValue", ""), "the MinValue sentinel is back: it ties 'bad' with a valid 0001-01-01"


# --- r7 (sol r6 on 3671119d: ADV-A1 revision EXPRESSIONS under refs/ were read as literal refnames) ---------------------
# r6 sent every refs/* input to `show-ref --verify --hash`, which only knows exact refnames, so `refs/remotes/fork/master~1`
# and `refs/remotes/fork/master^{commit}` became "does not exist" / unknown and the currency refusal was skipped. r7: a full
# refname with no revision operator keeps the exact-ref read; anything else resolves ONCE through rev-parse to a commit SHA.
R7_EXPRS = ["refs/remotes/fork/master~1", "refs/remotes/fork/master^{commit}"]


def _r7_repo(tmp_path):
    """A (x.ps1='a') <- B (x.ps1='b'); refs/remotes/fork/master = B. Returns (repo, A, B). ~1 names A, ^{commit} names B."""
    repo, sha_a, sha_b = _r6_race_repo(tmp_path)
    git(repo, "update-ref", R6_REF, sha_b)
    return repo, sha_a, sha_b


@pytest.mark.parametrize("expr", R7_EXPRS)
def test_r7_a1_the_currency_guard_resolves_a_revision_expression_under_refs_and_compares_content(tmp_path, expr):
    repo, sha_a, sha_b = _r7_repo(tmp_path)
    script = repo / "x.ps1"
    script.write_text("'b'\n", encoding="utf-8")          # the disk copy equals B's blob
    guard = COORD / "assert-script-currency.ps1"
    body = ("try { $res = & '" + str(guard).replace("'", "''") + "' -ScriptPath '" + str(script).replace("'", "''") + "' -Ref '" + expr + "' -PassThru } catch { }\n"
            "if ($null -eq $res) { [pscustomobject]@{ status = 'threw-stale' } | ConvertTo-Json -Compress } else { @($res)[0] | ConvertTo-Json -Compress }\n")
    doc = _r6_last_json(_r6_run(tmp_path, repo, body, "r7-currency.ps1", env={**os.environ, "MLV_ALLOW_STALE_TOOLS": ""}))
    # ~1 is A ('a'): the disk copy differs, so the stale refusal must fire. ^{commit} is B: the disk copy matches.
    assert doc["status"] == ("threw-stale" if expr.endswith("~1") else "current"), (expr, doc)


@pytest.mark.parametrize("expr", R7_EXPRS)
def test_r7_a1_the_ratio_guard_resolves_a_revision_expression_under_refs(tmp_path, expr):
    repo, sha_a, sha_b = _r7_repo(tmp_path)
    body = ("& '" + str(RATIO_GUARD).replace("'", "''") + "' -RepoRoot '" + str(repo).replace("'", "''") + "' -SourceRef '" + expr + "' -AsOfEpoch 1893456000\n")
    doc = _r6_last_json(_r6_run(tmp_path, repo, body, "r7-ratio.ps1"))
    assert doc["sourceSha"] == (sha_a if expr.endswith("~1") else sha_b), (expr, doc)


@pytest.mark.parametrize("expr", R7_EXPRS)
def test_r7_a1_the_retire_merge_gate_resolves_a_revision_expression_under_refs_before_the_ancestry_test(tmp_path, expr):
    repo, sha_a, sha_b = _r7_repo(tmp_path)
    wt = tmp_path / "r7wt"
    # ~1 names A: a worktree at B is NOT an ancestor of A (unmerged). ^{commit} names B: a worktree at A IS an ancestor of B.
    git(repo, "worktree", "add", "--detach", str(wt), sha_b if expr.endswith("~1") else sha_a)
    body = (". '" + str(RETIRE).replace("'", "''") + "'\n"
            "$snap = [pscustomobject]@{ Procs = @(); SelfPids = @($PID) }\n"
            "$d = Invoke-RetireLaneWorktree -WorkDir '" + str(wt).replace("'", "''") + "' -MergeTarget '" + expr + "' -ProcessSnapshot $snap\n"
            "[pscustomobject]@{ action = [string]$d.action; reason = [string]$d.reason } | ConvertTo-Json -Compress\n")
    doc = _r6_last_json(_r6_run(tmp_path, repo, body, "r7-retire.ps1"))
    assert "merge target ref missing" not in doc["reason"] and "merge-base" not in doc["reason"], (expr, doc)
    if expr.endswith("~1"):
        assert doc["reason"].startswith("unmerged"), (expr, doc)
    else:
        assert not doc["reason"].startswith("unmerged"), (expr, doc)


def test_r7_a1_every_site_keeps_the_exact_ref_read_for_a_plain_refname_and_resolves_anything_else_once_in_source():
    for path, var in ((COORD / "assert-script-currency.ps1", "$refBase"), (RATIO_GUARD, "$refBase"), (RETIRE, "$mergeBase")):
        text = path.read_text(encoding="utf-8")
        assert "show-ref --verify --hash " + var in text, path
        assert "rev-parse --verify --quiet --end-of-options" in text, path


# --- r8 (sol r7 on c40c2d32: ADV-A1 a revision expression under refs/ resolved its BASE NAME through git's dwim lookup) --
# r7 sent `refs/remotes/fork/master~1` / `...^{commit}` WHOLE to `rev-parse`. With the exact ref absent and a tag
# refs/tags/refs/remotes/fork/master present, dwim resolved the base through the tag. r8: split at the FIRST revision
# operator (~ ^ @{ :); a full-refname base is read ONCE with `show-ref --verify --hash` (missing = the site's typed
# refusal) and only `<sha><suffix>^{commit}` is resolved. The exact ref is P <- A <- B chain: ref = A, shadow tag = B.
R8_EXPRS = ["refs/remotes/fork/master~1", "refs/remotes/fork/master^{commit}"]


def _r8_repo(tmp_path, ref_present):
    """P (x.ps1='p') <- A (x.ps1='a') <- B (x.ps1='b'). refs/remotes/fork/master = A (absent unless ref_present); shadow
    tag refs/tags/refs/remotes/fork/master = B; refs/remotes/other/x = B. Returns (repo, P, A, B). Through the ref: ~1 = P,
    ^{commit} = A. Through the shadow tag: ~1 = A, ^{commit} = B - every answer differs."""
    repo = tmp_path / "r8repo"
    repo.mkdir()
    init_repo(repo)
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    shas = []
    for name in ("p", "a", "b"):
        (repo / "x.ps1").write_text("'%s'\n" % name, encoding="utf-8")
        git(repo, "add", "x.ps1")
        git(repo, "commit", "-q", "-m", name.upper())
        shas.append(git(repo, "rev-parse", "HEAD"))
    sha_p, sha_a, sha_b = shas
    if ref_present:
        git(repo, "update-ref", R6_REF, sha_a)
    git(repo, "update-ref", R6_SHADOW_TAG, sha_b)
    git(repo, "update-ref", "refs/remotes/other/x", sha_b)
    return repo, sha_p, sha_a, sha_b


def _r8_currency(tmp_path, repo, expr, disk, name):
    script = repo / "x.ps1"
    script.write_text(disk, encoding="utf-8")
    guard = COORD / "assert-script-currency.ps1"
    body = ("try { $res = & '" + str(guard).replace("'", "''") + "' -ScriptPath '" + str(script).replace("'", "''") + "' -Ref '" + expr + "' -PassThru } catch { }\n"
            "if ($null -eq $res) { [pscustomobject]@{ status = 'threw-stale' } | ConvertTo-Json -Compress } else { @($res)[0] | ConvertTo-Json -Compress }\n"
            "[pscustomobject]@{ r8fired = $global:R6RaceFired } | ConvertTo-Json -Compress\n")
    return _r8_merge_fired(_r6_run(tmp_path, repo, body, name, env={**os.environ, "MLV_ALLOW_STALE_TOOLS": ""}))


def _r8_merge_fired(stdout):
    """The harness prints the site's JSON, then {r8fired}; merge them so a test can assert the race really fired."""
    lines = [ln for ln in stdout.splitlines() if ln.strip()]
    doc = json.loads(lines[-2])
    doc["fired"] = json.loads(lines[-1])["r8fired"]
    return doc


def _r8_ratio(tmp_path, repo, expr, name):
    body = ("& '" + str(RATIO_GUARD).replace("'", "''") + "' -RepoRoot '" + str(repo).replace("'", "''") + "' -SourceRef '" + expr + "' -AsOfEpoch 1893456000\n"
            "[pscustomobject]@{ r8fired = $global:R6RaceFired } | ConvertTo-Json -Compress\nexit 0\n")
    return _r8_merge_fired(_r6_run(tmp_path, repo, body, name))


def _r8_retire(tmp_path, repo, wt_sha, expr, name):
    wt = tmp_path / ("wt-" + name)
    git(repo, "worktree", "add", "--detach", str(wt), wt_sha)
    body = (". '" + str(RETIRE).replace("'", "''") + "'\n"
            "$snap = [pscustomobject]@{ Procs = @(); SelfPids = @($PID) }\n"
            "$d = Invoke-RetireLaneWorktree -WorkDir '" + str(wt).replace("'", "''") + "' -MergeTarget '" + expr + "' -ProcessSnapshot $snap\n"
            "[pscustomobject]@{ action = [string]$d.action; reason = [string]$d.reason; fired = $global:R6RaceFired } | ConvertTo-Json -Compress\n")
    return _r6_last_json(_r6_run(tmp_path, repo, body, name + ".ps1"))


def test_r8_g7_the_fixture_really_resolves_the_missing_base_through_the_shadow_tag(tmp_path):
    repo, sha_p, sha_a, sha_b = _r8_repo(tmp_path, ref_present=False)
    for expr, want in ((R8_EXPRS[0], sha_a), (R8_EXPRS[1], sha_b)):
        got = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", "--end-of-options", expr + "^{commit}"],
                             capture_output=True, text=True)
        assert got.returncode == 0 and got.stdout.strip() == want, (expr, got.stdout, got.stderr)


@pytest.mark.parametrize("expr", R8_EXPRS + ["refs/remotes/fork/master^{commit}^{commit}"])
def test_r8_g7_the_currency_guard_refuses_an_absent_base_and_never_uses_the_shadow_tag(tmp_path, expr):
    repo, sha_p, sha_a, sha_b = _r8_repo(tmp_path, ref_present=False)
    doc = _r8_currency(tmp_path, repo, expr, "'b'\n", "r8-cur-absent.ps1")      # disk == B: the shadow tag would read 'current'
    assert doc["status"] == "unknown" and "does not exist" in doc["detail"], (expr, doc)


@pytest.mark.parametrize("expr", R8_EXPRS + ["refs/remotes/fork/master^{commit}^{commit}"])
def test_r8_g7_the_ratio_guard_refuses_an_absent_base_and_never_uses_the_shadow_tag(tmp_path, expr):
    repo, sha_p, sha_a, sha_b = _r8_repo(tmp_path, ref_present=False)
    doc = _r8_ratio(tmp_path, repo, expr, "r8-ratio-absent.ps1")
    assert doc["errorCode"] == "ERROR_REF_UNRESOLVED" and doc["sourceSha"] == "", (expr, doc)


@pytest.mark.parametrize("expr", R8_EXPRS)
def test_r8_g7_the_retire_merge_gate_refuses_an_absent_base_and_never_uses_the_shadow_tag(tmp_path, expr):
    repo, sha_p, sha_a, sha_b = _r8_repo(tmp_path, ref_present=False)
    doc = _r8_retire(tmp_path, repo, sha_a if expr.endswith("~1") else sha_b, expr, "r8-ret-absent")
    assert doc["action"] == "kept" and doc["reason"].startswith("cannot-determine: merge target ref missing"), (expr, doc)


@pytest.mark.parametrize("expr", R8_EXPRS)
def test_r8_g7_the_currency_guard_uses_the_captured_sha_when_the_base_vanishes_after_the_read(tmp_path, expr):
    repo, sha_p, sha_a, sha_b = _r8_repo(tmp_path, ref_present=True)
    # captured A: ~1 is P ('p'), ^{commit} is A ('a'). The shadow tag would give A ('a') and B ('b').
    disk = "'p'\n" if expr.endswith("~1") else "'a'\n"
    doc = _r8_currency(tmp_path, repo, expr, disk, "r8-cur-race.ps1")
    assert doc["fired"] is True, (expr, doc)
    assert doc["status"] == "current", (expr, doc)


@pytest.mark.parametrize("expr", R8_EXPRS)
def test_r8_g7_the_ratio_guard_uses_the_captured_sha_when_the_base_vanishes_after_the_read(tmp_path, expr):
    repo, sha_p, sha_a, sha_b = _r8_repo(tmp_path, ref_present=True)
    doc = _r8_ratio(tmp_path, repo, expr, "r8-ratio-race.ps1")
    assert doc["fired"] is True, (expr, doc)
    assert doc["sourceSha"] == (sha_p if expr.endswith("~1") else sha_a), (expr, doc)


@pytest.mark.parametrize("expr", R8_EXPRS)
def test_r8_g7_the_retire_merge_gate_uses_the_captured_sha_when_the_base_vanishes_after_the_read(tmp_path, expr):
    repo, sha_p, sha_a, sha_b = _r8_repo(tmp_path, ref_present=True)
    # captured A: ~1 = P, ^{commit} = A. A worktree at A is not an ancestor of P; one at B is not an ancestor of A.
    # Through the shadow tag (~1 = A, ^{commit} = B) each would read as merged.
    doc = _r8_retire(tmp_path, repo, sha_a if expr.endswith("~1") else sha_b, expr, "r8-ret-race")
    assert doc["fired"] is True, (expr, doc)
    assert doc["reason"].startswith("unmerged"), (expr, doc)


def test_r8_g7_every_site_splits_at_the_first_revision_operator_and_reads_the_base_once_in_source():
    for path in (COORD / "assert-script-currency.ps1", RATIO_GUARD, RETIRE):
        text = path.read_text(encoding="utf-8")
        assert "(?<base>.*?)(?<suffix>(?:[~^:]|@\\{).*)" in text, path
        assert "show-ref --verify --hash $" in text, path
        assert "rev-parse --verify --quiet --end-of-options" in text, path


# --- r9 (sol r8 ADV-A1 / Grok G8 / Dot a71eec35: a reflog suffix cannot ride on a SHA) -----------------------------------
# r8 rewrote `refs/remotes/fork/master@{1}` to `<sha>@{1}`, which git rejects, so every site read a VALID reflog expression
# as unresolved - and the currency guard is fail-OPEN on `unknown`. No default caller uses reflog syntax, so r9 REFUSES an
# expression whose base is a full refname and whose suffix contains `@{`, fail-CLOSED, with a typed site-specific refusal:
#   assert-script-currency.ps1  status 'refused-reflog' (PassThru) and a THROW (like 'stale'); never 'unknown'
#   Test-ProductRatioGuard.ps1  errorCode ERROR_REF_REFLOG_REFUSED, exit 3
#   Retire-LaneWorktree.ps1     kept, reason 'cannot-determine: merge target uses a reflog selector (@{) ...'
R9_REFLOG_EXPRS = ["refs/remotes/fork/master@{1}", "refs/remotes/fork/master@{1}^{commit}"]


def _r9_repo(tmp_path):
    """A (x.ps1='a') then B (x.ps1='b'); refs/remotes/fork/master was set to A, then to B: a TWO-ENTRY reflog, so git itself
    resolves refs/remotes/fork/master@{1} to A. Returns (repo, A, B)."""
    repo = tmp_path / "r9repo"
    repo.mkdir()
    init_repo(repo)
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    shas = []
    for name in ("a", "b"):
        (repo / "x.ps1").write_text("'%s'\n" % name, encoding="utf-8")
        git(repo, "add", "x.ps1")
        git(repo, "commit", "-q", "-m", name.upper())
        shas.append(git(repo, "rev-parse", "HEAD"))
    git(repo, "update-ref", "--create-reflog", "-m", "first", R6_REF, shas[0])
    git(repo, "update-ref", "--create-reflog", "-m", "second", R6_REF, shas[1])
    return repo, shas[0], shas[1]


def test_r9_adv_a1_the_fixture_has_a_valid_two_entry_reflog(tmp_path):
    """Only meaningful if git itself resolves the expression: @{1} is A, and <sha>@{1} (the r8 rewrite) is rejected."""
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    ok = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", R6_REF + "@{1}^{commit}"], capture_output=True, text=True)
    assert ok.returncode == 0 and ok.stdout.strip() == sha_a, (ok.stdout, ok.stderr)
    bad = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", sha_b + "@{1}^{commit}"], capture_output=True, text=True)
    assert bad.returncode != 0, bad.stdout


@pytest.mark.parametrize("expr", R9_REFLOG_EXPRS)
def test_r9_adv_a1_the_currency_guard_refuses_a_reflog_selector_fail_closed_with_its_own_status(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    script = repo / "x.ps1"
    script.write_text("'zzz-stale'\n", encoding="utf-8")        # differs from every ref: only a refusal stops this copy
    guard = COORD / "assert-script-currency.ps1"
    body = ("$o = @(); $threw = $false\n"
            "try { & '" + str(guard).replace("'", "''") + "' -ScriptPath '" + str(script).replace("'", "''") + "' -Ref '" + expr + "' -PassThru | ForEach-Object { $o += $_ } } catch { $threw = $true }\n"
            "[pscustomobject]@{ status = $(if ($o.Count) { [string]$o[0].status } else { 'none' }); threw = $threw } | ConvertTo-Json -Compress\n")
    doc = _r6_last_json(_r6_run(tmp_path, repo, body, "r9-currency.ps1", env={**os.environ, "MLV_ALLOW_STALE_TOOLS": ""}))
    assert doc["status"] == "refused-reflog" and doc["threw"] is True, (expr, doc)


@pytest.mark.parametrize("expr", R9_REFLOG_EXPRS)
def test_r9_adv_a1_the_ratio_guard_refuses_a_reflog_selector_with_its_own_error_code(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    doc = _r8_ratio(tmp_path, repo, expr, "r9-ratio.ps1")
    assert doc["errorCode"] == "ERROR_REF_REFLOG_REFUSED" and doc["verdict"] == "ERROR" and doc["sourceSha"] == "", (expr, doc)


@pytest.mark.parametrize("expr", R9_REFLOG_EXPRS)
def test_r9_adv_a1_the_retire_merge_gate_refuses_a_reflog_selector_with_its_own_reason(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    doc = _r8_retire(tmp_path, repo, sha_a, expr, "r9-ret")
    assert doc["action"] == "kept" and doc["reason"].startswith("cannot-determine: merge target uses a reflog selector"), (expr, doc)


def test_r9_adv_a1_every_site_names_its_typed_reflog_refusal_in_source():
    for path, token in ((COORD / "assert-script-currency.ps1", "refused-reflog"), (RATIO_GUARD, "ERROR_REF_REFLOG_REFUSED"),
                        (RETIRE, "merge target uses a reflog selector")):
        text = path.read_text(encoding="utf-8")
        assert token in text, path
        assert r"@\{" in text, path


# --- r10 (sol r9 on feec4eda: ADV-A1 Unicode whitespace in a refname, ADV-A2 `@{` inside a ^{/regex} search) -------------
# ADV-A1: the full-refname classifier used `\s`, which .NET makes Unicode-aware (NBSP, EM SPACE, ...). Git accepts such a
# refname, so the classifier said "not a full refname", the exact-ref read and the r9 reflog refusal were skipped, and the
# whole expression went to rev-parse - which honoured the reflog (fail-open in the currency guard). The class is now
# ASCII-whitespace-only, so a base is classified the same with or without a non-ASCII space.
# ADV-A2: r9 refused any `@{` in the suffix, which also refused a valid commit-message search `refs/x^{/foo@{1}}`. Only an
# actual reflog selector (a `@{` outside a `^{/...}` search group) is refused now.
R10_UNICODE_SPACES = ["0x00A0", "0x2003"]


def _r10_name_ps(cp):
    return "('refs/remotes/fork/topic' + [char]" + cp + " + 'x')"


def _r10_unicode_repo(tmp_path, cp):
    """A (x.ps1='a') then B (x.ps1='b'); a ref whose NAME holds a Unicode space was set to A, then B: a two-entry reflog."""
    repo = tmp_path / "r10repo"
    repo.mkdir()
    init_repo(repo)
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    shas = []
    for name in ("a", "b"):
        (repo / "x.ps1").write_text("'%s'\n" % name, encoding="utf-8")
        git(repo, "add", "x.ps1")
        git(repo, "commit", "-q", "-m", name.upper())
        shas.append(git(repo, "rev-parse", "HEAD"))
    ref = "refs/remotes/fork/topic" + chr(int(cp, 16)) + "x"
    git(repo, "update-ref", "--create-reflog", "-m", "first", ref, shas[0])
    git(repo, "update-ref", "--create-reflog", "-m", "second", ref, shas[1])
    return repo, shas[0], shas[1], ref


def _r10_site(tmp_path, repo, site, expr_ps, name, disk="'a'\n", wt_sha=None):
    """Run one of the three sites with a PowerShell expression for the ref; returns the site's result as a dict."""
    q = lambda p: str(p).replace("'", "''")
    if site == "currency":
        script = repo / "x.ps1"
        script.write_text(disk, encoding="utf-8")
        body = ("$expr = " + expr_ps + "\n$o = @(); $threw = $false\n"
                "try { & '" + q(COORD / "assert-script-currency.ps1") + "' -ScriptPath '" + q(script) + "' -Ref $expr -PassThru | ForEach-Object { $o += $_ } } catch { $threw = $true }\n"
                "[pscustomobject]@{ status = $(if ($o.Count) { [string]$o[0].status } else { 'none' }); threw = $threw } | ConvertTo-Json -Compress\n")
        return _r6_last_json(_r6_run(tmp_path, repo, body, name + ".ps1", env={**os.environ, "MLV_ALLOW_STALE_TOOLS": ""}))
    if site == "ratio":
        body = ("$expr = " + expr_ps + "\n& '" + q(RATIO_GUARD) + "' -RepoRoot '" + q(repo) + "' -SourceRef $expr -AsOfEpoch 1893456000\n"
                "[pscustomobject]@{ r8fired = $global:R6RaceFired } | ConvertTo-Json -Compress\nexit 0\n")
        return _r8_merge_fired(_r6_run(tmp_path, repo, body, name + ".ps1"))
    wt = tmp_path / ("wt-" + name)
    git(repo, "worktree", "add", "--detach", str(wt), wt_sha)
    body = ("$expr = " + expr_ps + "\n. '" + q(RETIRE) + "'\n"
            "$snap = [pscustomobject]@{ Procs = @(); SelfPids = @($PID) }\n"
            "$d = Invoke-RetireLaneWorktree -WorkDir '" + q(wt) + "' -MergeTarget $expr -ProcessSnapshot $snap -WhatIf\n"
            "[pscustomobject]@{ action = [string]$d.action; reason = [string]$d.reason; workDir = [string]$d.workDir; head = [string]$d.head } | ConvertTo-Json -Compress\n")
    doc = _r6_last_json(_r6_run(tmp_path, repo, body, name + ".ps1"))
    doc["wt"] = str(wt)       # r15: the worktree this call was asked to retire, for the exact-target assertion
    return doc


@pytest.mark.parametrize("cp", R10_UNICODE_SPACES)
def test_r10_adv_a1_the_fixture_ref_with_a_unicode_space_has_a_valid_reflog_git_accepts(tmp_path, cp):
    repo, sha_a, sha_b, ref = _r10_unicode_repo(tmp_path, cp)
    ok = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", ref + "@{1}^{commit}"], capture_output=True, text=True)
    assert ok.returncode == 0 and ok.stdout.strip() == sha_a, (cp, ok.stdout, ok.stderr)
    assert subprocess.run(["git", "check-ref-format", ref]).returncode == 0, ref


@pytest.mark.parametrize("cp", R10_UNICODE_SPACES)
def test_r10_adv_a1_the_currency_guard_refuses_a_reflog_on_a_unicode_space_refname_fail_closed(tmp_path, cp):
    repo, sha_a, sha_b, ref = _r10_unicode_repo(tmp_path, cp)
    # disk == A's blob: the bypass reads the reflog entry A, reports 'current' and never throws.
    doc = _r10_site(tmp_path, repo, "currency", "(" + _r10_name_ps(cp) + " + '@{1}')", "r10-cur-uni")
    assert doc["status"] == "refused-reflog" and doc["threw"] is True, (cp, doc)


@pytest.mark.parametrize("cp", R10_UNICODE_SPACES)
def test_r10_adv_a1_the_ratio_guard_refuses_a_reflog_on_a_unicode_space_refname(tmp_path, cp):
    repo, sha_a, sha_b, ref = _r10_unicode_repo(tmp_path, cp)
    doc = _r10_site(tmp_path, repo, "ratio", "(" + _r10_name_ps(cp) + " + '@{1}')", "r10-ratio-uni")
    assert doc["errorCode"] == "ERROR_REF_REFLOG_REFUSED" and doc["sourceSha"] == "", (cp, doc)


@pytest.mark.parametrize("cp", R10_UNICODE_SPACES)
def test_r10_adv_a1_the_retire_merge_gate_refuses_a_reflog_on_a_unicode_space_refname(tmp_path, cp):
    repo, sha_a, sha_b, ref = _r10_unicode_repo(tmp_path, cp)
    doc = _r10_site(tmp_path, repo, "retire", "(" + _r10_name_ps(cp) + " + '@{1}')", "r10-ret-uni", wt_sha=sha_a)
    assert doc["action"] == "kept" and doc["reason"].startswith("cannot-determine: merge target uses a reflog selector"), (cp, doc)


@pytest.mark.parametrize("cp", R10_UNICODE_SPACES)
def test_r10_adv_a1_a_unicode_space_refname_gets_the_exact_ref_read_at_every_site(tmp_path, cp):
    """The ref is ABSENT but a same-named shadow tag exists: the exact-ref read must refuse it, as for an ASCII name."""
    repo, sha_a, sha_b, ref = _r10_unicode_repo(tmp_path, cp)
    git(repo, "update-ref", "refs/tags/" + ref, sha_b)
    git(repo, "update-ref", "refs/remotes/other/x", sha_b)       # keeps the retire gate past its 'unpushed' check (as in r8)
    git(repo, "update-ref", "-d", ref)
    expr = "(" + _r10_name_ps(cp) + " + '~1')"
    cur = _r10_site(tmp_path, repo, "currency", expr, "r10-cur-uni-absent", disk="'a'\n")      # shadow tag ~1 = A would read 'current'
    assert cur["status"] == "unknown", (cp, cur)
    rat = _r10_site(tmp_path, repo, "ratio", expr, "r10-ratio-uni-absent")
    assert rat["errorCode"] == "ERROR_REF_UNRESOLVED" and rat["sourceSha"] == "", (cp, rat)
    ret = _r10_site(tmp_path, repo, "retire", expr, "r10-ret-uni-absent", wt_sha=sha_a)
    assert ret["reason"].startswith("cannot-determine: merge target ref missing"), (cp, ret)


R10_SEARCH_EXPR = R6_REF + "^{/foo@{1}}"


def _r10_search_repo(tmp_path):
    """A (message 'foo@ A', x.ps1='a') <- B (message 'B', x.ps1='b'); refs/remotes/fork/master = B. The commit-message
    search `^{/foo@{1}}` (regex foo@ with an interval) names A and contains the characters `@{`. Returns (repo, A, B)."""
    repo = tmp_path / "r10search"
    repo.mkdir()
    init_repo(repo)
    git(repo, "config", "user.email", "t@example.invalid")
    git(repo, "config", "user.name", "t")
    shas = []
    for name, msg in (("a", "foo@ A"), ("b", "B")):
        (repo / "x.ps1").write_text("'%s'\n" % name, encoding="utf-8")
        git(repo, "add", "x.ps1")
        git(repo, "commit", "-q", "-m", msg)
        shas.append(git(repo, "rev-parse", "HEAD"))
    git(repo, "update-ref", R6_REF, shas[1])
    return repo, shas[0], shas[1]


def test_r10_adv_a2_the_fixture_search_expression_is_a_valid_non_reflog_revision(tmp_path):
    repo, sha_a, sha_b = _r10_search_repo(tmp_path)
    ok = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", R10_SEARCH_EXPR + "^{commit}"], capture_output=True, text=True)
    assert ok.returncode == 0 and ok.stdout.strip() == sha_a, (ok.stdout, ok.stderr)


def test_r10_adv_a2_the_currency_guard_resolves_a_search_expression_containing_at_brace(tmp_path):
    repo, sha_a, sha_b = _r10_search_repo(tmp_path)
    doc = _r10_site(tmp_path, repo, "currency", "'" + R10_SEARCH_EXPR + "'", "r10-cur-search", disk="'a'\n")
    assert doc["status"] == "current" and doc["threw"] is False, doc          # A's blob; a refusal would be 'refused-reflog'


def test_r10_adv_a2_the_ratio_guard_resolves_a_search_expression_containing_at_brace(tmp_path):
    repo, sha_a, sha_b = _r10_search_repo(tmp_path)
    doc = _r10_site(tmp_path, repo, "ratio", "'" + R10_SEARCH_EXPR + "'", "r10-ratio-search")
    assert doc.get("errorCode") in (None, "") and doc["sourceSha"] == sha_a, doc


def test_r10_adv_a2_the_retire_merge_gate_resolves_a_search_expression_containing_at_brace(tmp_path):
    repo, sha_a, sha_b = _r10_search_repo(tmp_path)
    doc = _r10_site(tmp_path, repo, "retire", "'" + R10_SEARCH_EXPR + "'", "r10-ret-search", wt_sha=sha_a)
    assert "reflog selector" not in doc["reason"] and "merge target ref missing" not in doc["reason"] and "merge-base" not in doc["reason"], doc
    assert not doc["reason"].startswith("unmerged"), doc                       # a worktree at A IS an ancestor of A


R10_REAL_SELECTOR_BEHIND_A_SEARCH = ["refs/remotes/fork/master@{1}^{/foo}", "refs/remotes/fork/master@{1}^{/foo@{1}}"]


@pytest.mark.parametrize("expr", R10_REAL_SELECTOR_BEHIND_A_SEARCH)
def test_r10_adv_a2_an_actual_reflog_selector_is_still_refused_at_every_site_when_a_search_follows_it(tmp_path, expr):
    # r14: the refusal now reads the exact ref (show-ref) before it probes, and the r6 shim deletes the ref after the first
    # show-ref, so each site gets its own repo instead of sharing one that the first site has already emptied.
    subs = []
    for site in ("currency", "ratio", "retire"):
        sub = tmp_path / site
        sub.mkdir()
        subs.append((sub,) + tuple(_r9_repo(sub)))
    (sub, repo, sha_a, sha_b) = subs[0]
    cur = _r10_site(sub, repo, "currency", "'" + expr + "'", "r10-cur-real", disk="'a'\n")
    assert cur["status"] == "refused-reflog" and cur["threw"] is True, (expr, cur)
    (sub, repo, sha_a, sha_b) = subs[1]
    rat = _r10_site(sub, repo, "ratio", "'" + expr + "'", "r10-ratio-real")
    assert rat["errorCode"] == "ERROR_REF_REFLOG_REFUSED", (expr, rat)
    (sub, repo, sha_a, sha_b) = subs[2]
    ret = _r10_site(sub, repo, "retire", "'" + expr + "'", "r10-ret-real", wt_sha=sha_a)
    assert ret["reason"].startswith("cannot-determine: merge target uses a reflog selector"), (expr, ret)


def test_r10_every_site_classifies_a_full_refname_by_ascii_whitespace_and_strips_search_groups_in_source():
    for path in (COORD / "assert-script-currency.ps1", RATIO_GUARD, RETIRE):
        text = path.read_text(encoding="utf-8")
        assert r"[^?*\[\\\s]" not in text, (path, "the Unicode-aware \\s is back in the full-refname classifier")
        assert r"[^?*\[\\ \t\n\v\f\r]" in text, path
        assert r"\^\{/.*" not in text, (path, "r14: no regex strip of the ^{/...} search group may decide the reflog test (see test_r14_no_site_decides_reflog_by_a_regex_over_the_suffix)")


# --- r11 (Dot prior-key B3, old Sol r9 CR 6553630639): type the run rows BEFORE any comparison ---------------
# `gh run list --json databaseId,conclusion,createdAt,headSha,displayTitle` (gh 2.97.0, captured live in the r11 run's
# evidence\gh-run-list-merge-group.json: 50 rows) emits headSha / conclusion / createdAt / displayTitle as JSON STRINGS and
# databaseId as an integer. The export is written to disk and read back with ConvertFrom-Json, so the selector sees whatever
# the file holds; PowerShell's -eq coerces the RIGHT operand to the left operand's type, so `$true -eq 'success'` and
# `$true -eq <any non-empty sha>` are both True and an array on the left FILTERS instead of comparing. A row of the wrong
# shape is therefore excluded from every selection branch and counted in the label (never silently dropped).
R11_MALFORMED_TEXT = "; %d malformed run row(s) ignored (headSha/conclusion not a string or databaseId not a positive integer)"

# Two rows exactly as `gh run list` printed them (the head of evidence\gh-run-list-merge-group.json, 2026-11-01).
R11_REAL_ROWS = [
    {"conclusion": "success", "createdAt": "2026-11-01T04:26:11Z", "databaseId": 41273090820,
     "displayTitle": "Tests", "headSha": "df039a92e8af57d57b3594d466c09cf2947d3bc7"},
    {"conclusion": "success", "createdAt": "2026-10-31T17:43:10Z", "databaseId": 41225880883,
     "displayTitle": "Tests", "headSha": "124de5190698a0b0ffd8ba488f5a9eddb37e3e36"},
]


def _r11_malformed(n):
    return R11_MALFORMED_TEXT % n


def _r11_without(row, key):
    return {k: v for k, v in row.items() if k != key}


def test_r11_real_gh_row_shapes_are_accepted_unchanged(tmp_path):
    picked = _mgrs_select(tmp_path, R11_REAL_ROWS, "124de5190698a0b0ffd8ba488f5a9eddb37e3e36")
    assert picked == {"id": 41225880883, "label": MGRS_LABEL_LANDED + _mgrs_newer(1)}, picked
    assert "malformed" not in picked["label"]


# every non-string shape a headSha can take after ConvertFrom-Json: Boolean, null, number, array, object
R11_BAD_SHA = [
    pytest.param(True, MGRS_TIP, id="bool"),
    pytest.param(None, MGRS_TIP, id="null"),
    pytest.param(1, MGRS_TIP, id="number"),   # r13: the good row's tip must itself be a 40-hex sha (was the unrealistic "1")
    pytest.param([MGRS_TIP, "x"], MGRS_TIP, id="array"),
    pytest.param({"sha": MGRS_TIP}, MGRS_TIP, id="object"),
]


@pytest.mark.parametrize("bad,tip", R11_BAD_SHA)
def test_r11_a_non_string_head_sha_is_never_the_landed_run_and_is_counted_malformed(tmp_path, bad, tip):
    rows = [
        _mgrs_row(300, "2026-10-31T17:00:00Z", bad, "failure"),            # newest; wrong-typed headSha
        _mgrs_row(200, "2026-10-31T16:00:00Z", tip, "success"),            # the genuinely landed run
    ]
    assert _mgrs_select(tmp_path, rows, tip) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(1)}


def test_r11_a_missing_head_sha_property_is_malformed(tmp_path):
    rows = [_r11_without(_mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_TIP, "failure"), "headSha"),
            _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success")]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(1)}


R11_BAD_CONCLUSION = [
    pytest.param(True, id="bool"),
    pytest.param(None, id="null"),
    pytest.param(1, id="number"),
    pytest.param(["success"], id="array"),
    pytest.param({"c": "success"}, id="object"),
]


@pytest.mark.parametrize("bad", R11_BAD_CONCLUSION)
def test_r11_a_non_string_conclusion_is_never_a_success_and_is_counted_malformed(tmp_path, bad):
    rows = [
        _mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_OTHER, bad),           # newest; wrong-typed conclusion
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "failure"),
        _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_OTHER, "cancelled"),
    ]
    # no landed run and no real success: the newest WELL-TYPED row by createdAt, never the wrong-typed one
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_NEWEST + _r11_malformed(1)}


def test_r11_a_missing_conclusion_property_is_malformed(tmp_path):
    rows = [_r11_without(_mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_OTHER, "success"), "conclusion"),
            _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "success")]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_SUCCESS + _r11_malformed(1)}


R11_BAD_ID = [
    pytest.param(True, id="bool"),
    pytest.param(None, id="null"),
    pytest.param("300", id="string"),
    pytest.param([300], id="array"),
    pytest.param(1.5, id="fraction"),
    pytest.param(0, id="zero"),
    pytest.param(-5, id="negative"),
]


@pytest.mark.parametrize("bad", R11_BAD_ID)
def test_r11_a_database_id_that_is_not_a_positive_integer_is_never_selected(tmp_path, bad):
    rows = [
        _mgrs_row(bad, "2026-10-31T17:00:00Z", MGRS_TIP, "success"),       # newest and landed by sha, but its id cannot key a URL
        _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success"),
    ]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(1)}


def test_r11_every_label_branch_carries_the_malformed_count(tmp_path):
    bad = _mgrs_row(300, "2026-10-31T17:00:00Z", True, True)
    landed = _mgrs_select(tmp_path, [bad, _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "failure")], MGRS_TIP)
    success = _mgrs_select(tmp_path, [bad, _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "success")], MGRS_TIP)
    newest = _mgrs_select(tmp_path, [bad, _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "failure")], MGRS_TIP)
    assert landed == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(1)}, landed
    assert success == {"id": 200, "label": MGRS_LABEL_SUCCESS + _r11_malformed(1)}, success
    assert newest == {"id": 200, "label": MGRS_LABEL_NEWEST + _r11_malformed(1)}, newest


def test_r11_when_every_row_is_malformed_nothing_is_selected(tmp_path):
    rows = [_mgrs_row(300, "2026-10-31T17:00:00Z", True, True), _mgrs_row(200, "2026-10-31T16:00:00Z", None, ["success"])]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) is None


def test_r11_a_row_that_is_not_an_object_is_malformed(tmp_path):
    rows = ["not-a-row", 7, _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success")]
    assert _mgrs_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(2)}


def test_r11_the_export_reports_a_failed_row_when_runs_exist_but_none_is_usable():
    text = WORKSTREAM.read_text(encoding="utf-8")
    start = text.index("$pick = Select-MergeGroupJobsRun")
    tail = text[start:start + 3000]
    assert "elseif (@($runs).Count -gt 0)" in tail and "no usable run row" in tail, "an all-malformed export must surface a FAILED row"


# --- r12 (r11 adversary A1 + A2, hub ruling 2026-11-01): StrictMode-safe property reads and an ORDINAL comparison -------------
# A1: Invoke-Workstream.ps1 runs under `Set-StrictMode -Version Latest`, where `$row.headSha` on a row WITHOUT that property
# (or on a string / number row) throws PropertyNotFoundException. The r11 harness did not enable strict mode, so its
# missing-property tests passed while production's catch turned the throw into "(job graph) FAILED" instead of selecting the
# usable rows. The harness below runs the extracted selector under StrictMode Latest exactly as production does.
# A2: PowerShell's -eq AND -ceq both ignore an embedded NUL (measured on pwsh 7.6.9: "abc" -ceq ("abc" + [char]0) is True), so
# `<tip>` + NUL matched the landed tip and `success` + NUL counted as a success. Only [string]::Equals(.., Ordinal) tells them
# apart, and a value carrying any control character is refused as malformed in the first place.
def _r12_select(tmp_path, rows, tip, strict=True):
    """Like _mgrs_select, but the harness runs under Set-StrictMode -Version Latest (production's mode) unless strict=False."""
    fn = _extract_ps_function(tmp_path, WORKSTREAM, "Select-MergeGroupJobsRun")
    rows_file = tmp_path / "rows-r12.json"
    rows_file.write_text(json.dumps(rows), encoding="utf-8")
    harness = tmp_path / "r12-harness.ps1"
    harness.write_text(
        ("Set-StrictMode -Version Latest\n" if strict else "") + "$ErrorActionPreference='Stop'\n" + fn +
        "\n$rows=@(Get-Content -LiteralPath '" + str(rows_file).replace("'", "''") + "' -Raw | ConvertFrom-Json)\n"
        "$pick = Select-MergeGroupJobsRun -Runs $rows -MasterSha '" + tip.replace("'", "''") + "'\n"
        "if ($null -eq $pick) { 'NONE' } else { ([pscustomobject]@{ id = $pick.Run.databaseId; label = $pick.Label } | ConvertTo-Json -Compress) }\n",
        encoding="utf-8")
    out = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness)], text=True, capture_output=True)
    assert out.returncode == 0, out.stdout + out.stderr
    text = out.stdout.strip()
    return None if text == "NONE" else json.loads(text)


@pytest.mark.parametrize("missing", ["headSha", "conclusion", "databaseId"])
def test_r12_a_row_missing_a_property_is_counted_malformed_under_strict_mode(tmp_path, missing):
    rows = [_r11_without(_mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_TIP, "success"), missing),
            _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(1)}


def test_r12_non_object_rows_are_counted_malformed_under_strict_mode(tmp_path):
    rows = ["not-a-row", 7, True, [1, 2], _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(4)}


def test_r12_a_row_without_created_at_stays_usable_and_sorts_last_under_strict_mode(tmp_path):
    # createdAt is only a sort key: a row lacking it is not malformed (same as before r12), it just ranks behind any row that has one.
    rows = [_r11_without(_mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_OTHER, "failure"), "createdAt"),
            _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "failure")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_NEWEST}


@pytest.mark.parametrize("bad,tip", R11_BAD_SHA + [pytest.param(["a" * 40], "a" * 40, id="one-element-array")])
def test_r12_every_r11_non_string_head_sha_shape_still_holds_under_strict_mode(tmp_path, bad, tip):
    rows = [_mgrs_row(300, "2026-10-31T17:00:00Z", bad, "failure"), _mgrs_row(200, "2026-10-31T16:00:00Z", tip, "success")]
    assert _r12_select(tmp_path, rows, tip) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(1)}


@pytest.mark.parametrize("bad", R11_BAD_CONCLUSION + [pytest.param(["success"], id="one-element-array-dup")])
def test_r12_every_r11_non_string_conclusion_shape_still_holds_under_strict_mode(tmp_path, bad):
    rows = [_mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_OTHER, bad), _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "failure")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_NEWEST + _r11_malformed(1)}


@pytest.mark.parametrize("bad", R11_BAD_ID)
def test_r12_every_r11_bad_database_id_shape_still_holds_under_strict_mode(tmp_path, bad):
    rows = [_mgrs_row(bad, "2026-10-31T17:00:00Z", MGRS_TIP, "success"), _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(1)}


def test_r12_the_real_gh_rows_select_the_same_under_strict_mode(tmp_path):
    picked = _r12_select(tmp_path, R11_REAL_ROWS, "124de5190698a0b0ffd8ba488f5a9eddb37e3e36")
    assert picked == {"id": 41225880883, "label": MGRS_LABEL_LANDED + _mgrs_newer(1)}, picked


R12_CONTROL_SUFFIXES = [
    pytest.param(chr(0), id="nul"),
    pytest.param(chr(0) * 2, id="two-nuls"),
    pytest.param(chr(10), id="lf"),
    pytest.param(chr(9), id="tab"),
    pytest.param(chr(31), id="us"),
    pytest.param(chr(127), id="del"),
]


@pytest.mark.parametrize("suffix", R12_CONTROL_SUFFIXES)
def test_r12_a_head_sha_with_a_control_character_is_never_the_landed_run(tmp_path, suffix):
    rows = [_mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_TIP + suffix, "failure"),   # newest; the tip plus a control character
            _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success")]            # the genuinely landed run
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(1)}


@pytest.mark.parametrize("suffix", R12_CONTROL_SUFFIXES)
def test_r12_a_conclusion_with_a_control_character_is_never_a_success(tmp_path, suffix):
    rows = [_mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_OTHER, "success" + suffix),  # newest; "success" plus a control character
            _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "failure"),
            _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_OTHER, "success")]           # the real success
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 100, "label": MGRS_LABEL_SUCCESS + _r11_malformed(1)}


def test_r12_a_nul_polluted_row_alone_selects_nothing(tmp_path):
    # the only row is NUL-polluted in both fields: not landed, not a success, not selectable
    rows = [_mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_TIP + chr(0), "success" + chr(0))]
    assert _r12_select(tmp_path, rows, MGRS_TIP) is None


def test_r12_an_ordinal_comparison_is_pinned_in_the_selector_source():
    text = WORKSTREAM.read_text(encoding="utf-8")
    body = text[text.index("function Select-MergeGroupJobsRun"):text.index("function Get-ForkMasterTip")]
    assert "StringComparison]::Ordinal" in body, "headSha / conclusion must be compared ordinally ( -eq and -ceq both ignore an embedded NUL )"
    assert "$_.headSha -eq" not in body and "$_.headSha -ne" not in body and "$_.conclusion -eq" not in body
    assert "-ceq" not in body and "-cne" not in body, "-ceq still ignores an embedded NUL; use [string]::Equals(.., Ordinal)"


# All 50 rows of `gh run list --workflow Tests --event merge_group --json databaseId,conclusion,createdAt,headSha,displayTitle`
# (gh 2.97.0), captured live 2026-11-01 (r11 evidence gh-run-list-merge-group.json), as (databaseId, createdAt, headSha, conclusion).
R13_REAL_GH_CAPTURE = [
    (41273090820, "2026-11-01T04:26:11Z", "df039a92e8af57d57b3594d466c09cf2947d3bc7", "success"),
    (41225880883, "2026-10-31T17:43:10Z", "124de5190698a0b0ffd8ba488f5a9eddb37e3e36", "success"),
    (41218504235, "2026-10-31T16:11:57Z", "cdc186796424515a80e015f7d940a424e9af83e5", "success"),
    (41192640007, "2026-10-31T10:24:41Z", "a95d2c5dfcdada8696e2e6b7ac111cfd0a0793b8", "success"),
    (41191699415, "2026-10-31T10:11:01Z", "b45a065141eeea7395f2569457e8ff595bea7dbc", "success"),
    (41190240329, "2026-10-31T09:49:22Z", "ea9f2a998337e255a12c7ba6d9031f4619b384d0", "success"),
    (41187946375, "2026-10-31T09:15:23Z", "4ad66eb4123d1df9c36ca1480c164b606c390f47", "cancelled"),
    (41176707205, "2026-10-31T06:27:53Z", "0930a3dd68959c46e520415288e1170248eab805", "success"),
    (41172362927, "2026-10-31T05:22:48Z", "dd1cfc68627c4de41edb0ad5be42f40aaf81533d", "success"),
    (41167580702, "2026-10-31T04:12:14Z", "c10339878ee9bab3a8724ded95e8430ffafcf90e", "failure"),
    (41165941673, "2026-10-31T03:48:33Z", "928b89bc895014828fe2ca771296d0f70a54c0ca", "success"),
    (41139627093, "2026-10-30T22:40:06Z", "1018a13e219c78835609d0e598ae52f2176923a3", "success"),
    (41139162979, "2026-10-30T22:35:43Z", "08ec1afb9bc58b11e13312d79deff23c0976eba2", "success"),
    (41108668798, "2026-10-30T18:38:43Z", "8f22c6d15713ec688ce5ae100b66c49ed678140e", "success"),
    (41084135587, "2026-10-30T15:48:44Z", "524e1f2c1a66a1d09c838e25024b7eac82e7ee22", "success"),
    (41079011074, "2026-10-30T15:15:26Z", "4313beb3572daf5b6b4ed109866db36e8d254cb2", "success"),
    (41023754896, "2026-10-30T08:02:05Z", "dd99118ed65dca3292cad9a975d4fb304a997abc", "success"),
    (41006983968, "2026-10-30T05:11:01Z", "01f0f6d6e9317af83aa7658b6ae229b10bf108ef", "success"),
    (41003826294, "2026-10-30T04:36:22Z", "7f95a4841deefad6017b5ec040c8e4dd20adc1d8", "failure"),
    (41003824879, "2026-10-30T04:36:21Z", "c548d7aeea5f4f4343be2454a6abba2deefd2e29", "failure"),
    (41000650226, "2026-10-30T04:02:28Z", "412af7e65f001eb9144e5212c9c4c5d5692353f0", "failure"),
    (40997478763, "2026-10-30T03:27:27Z", "d0d63782cb484488d865af09c2b60694886d94c8", "success"),
    (40961846547, "2026-10-29T21:55:54Z", "49cdb6c01921eb8606bbd51ba3465334e9af5e44", "success"),
    (40959445779, "2026-10-29T21:38:08Z", "5fef282af8479f43da7f955ec3e28bdab7faafdc", "success"),
    (40958213988, "2026-10-29T21:29:24Z", "7719271d7b64b6af1a66c8b7c87dfbbeaffb85a3", "success"),
    (40926624385, "2026-10-29T18:00:01Z", "8b7cb2f28112024fe6b20e67a83afcf7b2cb4b23", "success"),
    (40925740088, "2026-10-29T17:54:17Z", "0cf275fd75ffa536dc3babd4176e7758fd42738e", "success"),
    (40871917397, "2026-10-29T12:16:31Z", "a013c733e2fd9d099a76be84d85bd592c4d90c7f", "success"),
    (40858861385, "2026-10-29T10:36:12Z", "cf598bd2b444b33b6ffb31f46746d2cc7456a696", "success"),
    (40836854562, "2026-10-29T07:39:38Z", "6281b50fa65844932b34fd9df606349223a47fd9", "success"),
    (40713497429, "2026-10-28T15:11:55Z", "293b0b818dd268d81bc5aa667b3ae7a021f02b24", "success"),
    (40713494260, "2026-10-28T15:11:54Z", "55c1405d26663fa63eac6c8e91467d28482e24f5", "success"),
    (40711418664, "2026-10-28T14:59:35Z", "daf11506e55c658b05158104699030c6320773fc", "failure"),
    (40710577449, "2026-10-28T14:54:28Z", "8c0ce8d9361eb2af06f391c8a5f703786c871052", "cancelled"),
    (40705077872, "2026-10-28T14:21:13Z", "27b81a47241905d2a0094c344ed11edd384d0314", "cancelled"),
    (40616742646, "2026-10-28T01:43:31Z", "038ba3357e262bfc866f82c2e3c9ba4b04f790fc", "success"),
    (40539446886, "2026-10-27T16:17:27Z", "685b91ad25e07b7b5e8ac46a558470db22021d19", "success"),
    (40509624873, "2026-10-27T13:09:47Z", "5175855f46b946e3ab180d750171d7229c17e383", "success"),
    (40509625455, "2026-10-27T13:09:47Z", "82a15395547db26c72f4dc31ae8d6734b54d2242", "success"),
    (40497267505, "2026-10-27T11:35:17Z", "f32ea2a2e9928d1081cccb9d0b29304825f693ea", "success"),
    (40458055327, "2026-10-27T05:55:16Z", "0154c55beae29baf06a2db717e675ac560d1cc98", "success"),
    (40413026689, "2026-10-26T22:30:58Z", "01ef201681f6581f4c6cef53d6419f64c0339393", "success"),
    (40399274068, "2026-10-26T20:50:58Z", "646b70ab1ddc19760f7ff6d311bc3c10ffc52b23", "success"),
    (40341411397, "2026-10-26T14:38:00Z", "b59662cd12c2783d3718f7b4da2b17392cd9d51a", "success"),
    (40303774121, "2026-10-26T09:58:51Z", "7eeef2013a016895b5bf205732b8f4b20d7f50a9", "success"),
    (40300657207, "2026-10-26T09:34:52Z", "3cc5364bebc5a7ade0960543b2f622538aa1ff33", "success"),
    (40253427805, "2026-10-26T01:16:36Z", "a235df4d4c47ab77056b0016f8c4a8443811a6a9", "success"),
    (40249431889, "2026-10-26T00:27:13Z", "5e1b6887c01bcc3f12ab8eb1b13ceef9f203edf5", "success"),
    (40243119527, "2026-10-25T23:04:54Z", "da8b230e2a08614c2a86eaa5d376ba66aa85cbac", "success"),
    (40235952520, "2026-10-25T21:32:12Z", "dfbfd54e25e186687b80981b1f1269706ed56083", "success"),
]


# --- r13 (hub ACK 6560764371 / Dot 6561311995 + 6561775338; r12 adversary A1): a headSha SCHEMA and the C1 control range ---------
# The hub promised a `^[0-9a-f]{40}$` headSha check at every selector branch. `gh run list --json headSha` emits a full lowercase
# 40-hex commit id (all 50 rows of the live capture below), so a row whose headSha is anything else is malformed: it is excluded
# from EVERY branch (landed filter, newer-off-tip count, success fallback, newest fallback) and counted in the malformed label.
# Uppercase hex is deliberately malformed (gh never emits it). r12's control-character predicate omitted U+0080-U+009F, so
# 'failure' + U+0085 was treated as well-formed and could be the newest-by-createdAt fallback.
R13_BAD_SHAS = [
    pytest.param("a" * 39, id="39-hex"),
    pytest.param("a" * 41, id="41-hex"),
    pytest.param("A" * 40, id="uppercase-hex"),
    pytest.param("a" * 39 + "B", id="one-uppercase-char"),
    pytest.param("a" * 40 + "\n", id="40-hex-plus-lf"),
    pytest.param("a" * 40 + " ", id="40-hex-plus-space"),
    pytest.param("a" * 40 + chr(0x85), id="40-hex-plus-c1-nel"),
    pytest.param(chr(0x80) + "a" * 40, id="c1-prefix"),
    pytest.param("g" * 40, id="40-non-hex"),
    pytest.param("zzz", id="zzz"),
    pytest.param("", id="empty"),
    pytest.param(1234567890, id="number"),
]


@pytest.mark.parametrize("bad", R13_BAD_SHAS)
def test_r13_a_head_sha_outside_the_schema_is_not_a_newer_off_tip_run(tmp_path, bad):
    # landed branch: the bad row is NEWER than the landed run. Before r13 a non-hex headSha with no control character counted
    # as "1 newer completed run(s) not at the local tip"; it is malformed instead and counted only in the malformed label.
    rows = [_mgrs_row(300, "2026-10-31T17:00:00Z", bad, "failure"), _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_TIP, "success")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_LANDED + _r11_malformed(1)}


@pytest.mark.parametrize("bad", R13_BAD_SHAS)
def test_r13_a_head_sha_outside_the_schema_is_never_the_success_fallback(tmp_path, bad):
    # success fallback (no landed run): the bad row is the newest success; the real older success must win.
    rows = [_mgrs_row(300, "2026-10-31T17:00:00Z", bad, "success"),
            _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "failure"),
            _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_OTHER, "success")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 100, "label": MGRS_LABEL_SUCCESS + _r11_malformed(1)}


@pytest.mark.parametrize("bad", R13_BAD_SHAS)
def test_r13_a_head_sha_outside_the_schema_is_never_the_newest_fallback(tmp_path, bad):
    # newest-by-createdAt fallback (no landed run, no success): the bad row is the newest; the well-formed one must win.
    rows = [_mgrs_row(300, "2026-11-01T17:00:00Z", bad, "failure"), _mgrs_row(200, "2026-11-01T16:00:00Z", MGRS_OTHER, "failure")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 200, "label": MGRS_LABEL_NEWEST + _r11_malformed(1)}


R13_C1_SUFFIXES = [
    pytest.param(chr(0x80), id="u0080"),
    pytest.param(chr(0x85), id="u0085-nel"),
    pytest.param(chr(0x9F), id="u009f"),
]


@pytest.mark.parametrize("suffix", R13_C1_SUFFIXES)
def test_r13_a_conclusion_with_a_c1_control_is_never_a_success(tmp_path, suffix):
    rows = [_mgrs_row(300, "2026-10-31T17:00:00Z", MGRS_OTHER, "success" + suffix),
            _mgrs_row(200, "2026-10-31T16:00:00Z", MGRS_OTHER, "failure"),
            _mgrs_row(100, "2026-10-31T15:00:00Z", MGRS_OTHER, "success")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) == {"id": 100, "label": MGRS_LABEL_SUCCESS + _r11_malformed(1)}


def test_r13_fallback_selection_c1_conclusion_row_is_not_the_newest_fallback(tmp_path):
    # Dot ask 6561775338 (literal inputs): MasterSha = 40 x 'a'; Row A 300 is newer with conclusion 'failure' + U+0085.
    rows = [_mgrs_row(300, "2026-11-01T17:00:00Z", "b" * 40, "failure" + chr(0x85)),
            _mgrs_row(200, "2026-11-01T16:00:00Z", "b" * 40, "failure")]
    picked = _r12_select(tmp_path, rows, "a" * 40)
    assert picked is not None and picked["id"] == 200, picked
    assert "1 malformed run row(s) ignored" in picked["label"], picked


def test_r13_fallback_selection_zzz_head_sha_row_is_not_the_newest_fallback(tmp_path):
    # Same shape for headSha: Row A headSha 'zzz', conclusion 'failure', newer.
    rows = [_mgrs_row(300, "2026-11-01T17:00:00Z", "zzz", "failure"),
            _mgrs_row(200, "2026-11-01T16:00:00Z", "b" * 40, "failure")]
    picked = _r12_select(tmp_path, rows, "a" * 40)
    assert picked is not None and picked["id"] == 200, picked
    assert "1 malformed run row(s) ignored" in picked["label"], picked


def test_r13_an_all_bad_head_sha_export_selects_nothing(tmp_path):
    rows = [_mgrs_row(300, "2026-11-01T17:00:00Z", "zzz", "success"), _mgrs_row(200, "2026-11-01T16:00:00Z", "A" * 40, "success")]
    assert _r12_select(tmp_path, rows, MGRS_TIP) is None


def _r13_real_rows():
    return [_mgrs_row(i, c, s, k) for (i, c, s, k) in R13_REAL_GH_CAPTURE]


def test_r13_control_the_real_50_row_gh_capture_is_all_usable_and_selects_as_before(tmp_path):
    assert len(R13_REAL_GH_CAPTURE) == 50 and all(re.fullmatch(r"[0-9a-f]{40}", s) for (_, _, s, _) in R13_REAL_GH_CAPTURE)
    landed = _r12_select(tmp_path, _r13_real_rows(), "124de5190698a0b0ffd8ba488f5a9eddb37e3e36")
    assert landed == {"id": 41225880883, "label": MGRS_LABEL_LANDED + _mgrs_newer(1)}, landed
    success = _r12_select(tmp_path, _r13_real_rows(), MGRS_TIP)    # no row is at this tip: newest success wins
    assert success == {"id": 41273090820, "label": MGRS_LABEL_SUCCESS}, success
    assert "malformed" not in landed["label"] and "malformed" not in success["label"]


def test_r13_the_schema_and_the_c1_range_are_pinned_in_the_selector_source():
    text = WORKSTREAM.read_text(encoding="utf-8")
    body = text[text.index("function Select-MergeGroupJobsRun"):text.index("function Get-ForkMasterTip")]
    assert "-cmatch '\\A[0-9a-f]{40}\\z'" in body, "headSha must be checked with the case-sensitive, end-anchored 40-hex schema"
    assert "[\\x00-\\x1F\\x7F-\\x9F]" in body, "the control-character predicate must cover C0, DEL and C1"


# --- r14 (sol r13 BLOCKER on 47a65674 + r13 adversary A1): a GREEDY `^{/.*}` strip hides an external reflog selector -----
# r10 stripped `^{/regex}` commit-message-search groups with the greedy `\^\{/.*\}` before testing for `@{`. Greedy `.*` runs to
# the LAST `}` in the suffix, so `refs/remotes/fork/master^{/search}^{}@{1}` lost its trailing `@{1}` (the `}` of `@{1}` is the
# last brace) and the typed reflog refusal never fired at any of the three sites. A first r14 attempt made the strip NON-greedy
# (`.*?`), which the r14 adversary (A1) showed wrongly REFUSED a valid search holding `{n}` before its `@{` (`^{/.*|a{1}foo@{1}}`:
# the group's first `}` is the interval's). No regex over the suffix can tell `^{/a}^{}@{1}` (selector) from `^{/a{1}x@{1}}`
# (search) by shape alone, and a second r14 attempt that let git decide (probe `<sha><suffix>^{commit}`) was refuted too: git itself
# resolves `<sha>^{}@{1}` and `<sha>^{/.*}^{}@{1}` (adversary A1 on 55f93997), so git is no oracle for the typed-refusal contract.
# The strip now follows the grammar: a search group is `^{/` + BRACE-BALANCED text + `}` (regex intervals `{n}` balance), matched
# with the .NET balancing-group pattern `\^\{/(?:[^{}]|\{(?<d>)|\}(?<-d>))*(?(d)(?!))\}`. A `@{` left after stripping balanced
# groups is an external selector and is refused fail-closed at all three sites; an unbalanced group is not stripped.
R14_HIDDEN_SELECTORS = [
    R6_REF + "^{/.*}^{}@{1}",            # adversary A1 (55f93997): the search MATCHES, the old fixtures' searches did not
    R6_REF + "^{}@{1}",                  # the simplest suffix that git itself resolves on a SHA
    R6_REF + "^{/B}^{}@{1}",
    # r15: `^{/.*}~1@{1}`, `^{/a{b}@{1}`, `^{/a}^{/b}@{1}` and `^{/a}~1@{1}` moved to R15_SEARCH_TEXT_TAILS: git's own end-anchored parse
    # reads each whole tail as ONE search (the last `^{` opens it and the final `}` closes it), so its `@{` is regex text, not a selector.
    R6_REF + "^{/a{1}x}^{}@{1}",         # a search holding {n}, then an external selector
    R6_REF + "^{/search}^{}@{1}",       # sol's catalogue input
    R6_REF + "^{/search}^{}@{0}",
    R6_REF + "^{/search}^{}@{2}",
    R6_REF + "^{/foo@{1}}^{}@{1}",       # a legitimate search followed by a real selector
]
R14_PLAIN_REFLOG_CONTROLS = ["refs/remotes/fork/master@{1}", "refs/remotes/fork/master@{0}", "refs/remotes/fork/master@{1}~1"]


@pytest.mark.parametrize("expr", R14_HIDDEN_SELECTORS + R14_PLAIN_REFLOG_CONTROLS)
def test_r14_the_currency_guard_refuses_a_reflog_selector_a_greedy_search_strip_would_hide(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    doc = _r10_site(tmp_path, repo, "currency", "'" + expr + "'", "r14-cur", disk="'a'\n")
    assert doc["status"] == "refused-reflog" and doc["threw"] is True, (expr, doc)


@pytest.mark.parametrize("expr", R14_HIDDEN_SELECTORS + R14_PLAIN_REFLOG_CONTROLS)
def test_r14_the_ratio_guard_refuses_a_reflog_selector_a_greedy_search_strip_would_hide(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    doc = _r10_site(tmp_path, repo, "ratio", "'" + expr + "'", "r14-ratio")
    assert doc["errorCode"] == "ERROR_REF_REFLOG_REFUSED", (expr, doc)


@pytest.mark.parametrize("expr", R14_HIDDEN_SELECTORS + R14_PLAIN_REFLOG_CONTROLS)
def test_r14_the_retire_merge_gate_refuses_a_reflog_selector_a_greedy_search_strip_would_hide(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    doc = _r10_site(tmp_path, repo, "retire", "'" + expr + "'", "r14-ret", wt_sha=sha_a)
    assert doc["action"] == "kept" and doc["reason"].startswith("cannot-determine: merge target uses a reflog selector"), (expr, doc)


# The adversary's own input and two siblings: valid searches that hold `{n}` and/or `@{n}` and DO resolve in git. They must not be
# refused by any site. Fixture (_r10_search_repo): A = 'foo@ A' (x.ps1='a'), B = 'B' (x.ps1='b'), refs/remotes/fork/master = B.
R14_VALID_SEARCHES = [
    (R6_REF + "^{/.*|a{1}foo@{1}}", "b"),     # adversary A1: `.*` matches the tip B
    (R6_REF + "^{/(a{1}|foo)@{1}}", "a"),     # `{1}` before the `@{1}`: only A's message has 'foo@'
    (R6_REF + "^{/foo@{1}}", "a"),            # the r10 control
]


@pytest.mark.parametrize("expr,disk", R14_VALID_SEARCHES)
def test_r14_a_valid_search_holding_braces_resolves_in_git_and_is_not_refused_by_any_site(tmp_path, expr, disk):
    def fresh(site):
        # the r6 shim deletes the ref right after the first show-ref, so each site gets its own repo
        sub = tmp_path / site
        sub.mkdir()
        return sub, _r10_search_repo(sub)

    sub, (repo, sha_a, sha_b) = fresh("currency")
    want = sha_a if disk == "a" else sha_b
    ok = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", expr + "^{commit}"], capture_output=True, text=True)
    assert ok.returncode == 0 and ok.stdout.strip() == want, (expr, ok.stdout, ok.stderr)
    cur = _r10_site(sub, repo, "currency", "'" + expr + "'", "r14-cur-valid", disk="'%s'\n" % disk)
    assert cur["status"] == "current" and cur["threw"] is False, (expr, cur)
    sub, (repo, sha_a, sha_b) = fresh("ratio")
    want = sha_a if disk == "a" else sha_b
    rat =_r10_site(sub, repo, "ratio", "'" + expr + "'", "r14-ratio-valid")
    assert rat.get("errorCode") in (None, "") and rat["sourceSha"] == want, (expr, rat)
    sub, (repo, sha_a, sha_b) = fresh("retire")
    ret = _r10_site(sub, repo, "retire", "'" + expr + "'", "r14-ret-valid", wt_sha=sha_a)
    _r15_assert_retired_exactly(ret, sha_a, expr)


def _r15_assert_retired_exactly(ret, sha_a, expr):
    """r15 (hub ACK 6565386601): the valid-search retirement must name the EXACT retirement target and action, not only lack two refusal
    reasons. The fixture worktree is detached at A (an ancestor of every target the valid searches resolve to) and the call is -WhatIf, so
    the disposition is action=would-retire, reason=ok, workDir=<the worktree asked for>, head=A, and nothing is removed. (A real retire with
    no -QuarantineRoot throws at Retire-LaneWorktree.ps1 `Join-Path $QuarantineRoot` after the rename probe - a base defect, recorded as
    an advisory in the r15 summary - which is why the pre-r15 "no refusal reason" assertion passed over a call that never reached ok.)"""
    assert ret["action"] == "would-retire" and ret["reason"] == "ok", (expr, ret)
    assert ret["workDir"] == ret["wt"] and ret["head"] == sha_a, (expr, ret)
    assert os.path.isdir(ret["wt"]), (expr, "-WhatIf must not remove the worktree", ret)


def test_r14_no_site_decides_reflog_by_a_regex_over_the_suffix():
    # The CLASS: a greedy or non-greedy `.*` strip of the `^{/...}` group cannot parse a brace-balanced search. No tools/ script keeps
    # either. (r14c's brace-balanced pattern was refuted in turn by `[}]` - Dot B1 - and is gone too: r15 pins the shared peel helper.)
    offenders = []
    for path in sorted((COORD.parent).rglob("*")):
        if path.suffix.lower() not in (".ps1", ".psm1", ".py", ".mjs") or path.name == "test_coordination_guardrails.py":
            continue
        for n, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if "\\^\\{/.*" in line:
                offenders.append("%s:%d" % (path, n))
    assert not offenders, offenders
    balanced = "(?(d)(?!))"
    for path in (COORD / "assert-script-currency.ps1", RATIO_GUARD, RETIRE):
        text = path.read_text(encoding="utf-8")
        assert balanced not in text, (path, "r15: the brace-balanced regex strip is back; the reflog test must go through Get-RevisionSuffixAfterPeel")
        assert text.count("function Get-RevisionSuffixAfterPeel") == 1 and len(re.findall(r"\(Get-RevisionSuffixAfterPeel \$\w+\)", text)) == 1, (path, "one definition and one call site")


# --- r15 (Dot B1 on a49424fb, delivery 925f2ec1): follow git's OWN end-anchored grammar, not a guess at brace balance ------------------
# `refs/remotes/fork/master^{/.*|[}]foo@{1}}` is a valid commit-message search (git resolves it). r14c's brace-balanced strip ended the
# group at the literal `}` inside the character class `[}]`, left `]foo@{1}}`, and refused it as a reflog selector. Four strip designs
# (greedy, non-greedy, git-probe, brace-balanced) were each refuted by a new shape because none followed git's grammar. r15 mirrors
# object-name.c: get_oid_1 drops a trailing `~N` / `^N`; peel_onion takes the LAST `^{` as the opener and the final `}` as the closer, and
# content starting with `/` is search text of ANY shape (`}` `[` `@{` included), while content that is empty or one of the object types is
# a peel. Anything else stops the parse. A `@{` left over is an external selector (typed refusal). One helper, three identical copies.
R15_VALID_SEARCHES = [
    (R6_REF + "^{/.*|[}]foo@{1}}", "b"),          # Dot B1: `.*` matches the tip B
    (R6_REF + "^{/[}]*foo@{1}}", "a"),            # `}` in a class, then `@{1}` as an interval: A's 'foo@'
    (R6_REF + "^{/[^}]*foo@{1}}", "a"),           # negated class holding `}`
    (R6_REF + "^{/(x|[}])*foo@{1}}", "a"),        # alternation + class
    (R6_REF + "^{/[}]*foo@{1}}~0", "a"),          # a trailing ancestor step after the search
    (R6_REF + "^{/[}]*foo@{1}}^{commit}", "a"),   # a trailing peel after the search
]
# Shapes the r14 tests listed as hidden selectors that git's grammar reads as ONE search (last `^{` .. final `}`): the `@{` is regex text.
# git resolves none of them (invalid or non-matching pattern), so the sites must report the ref as unresolved - not as a reflog refusal.
R15_SEARCH_TEXT_TAILS = [
    R6_REF + "^{/.*}~1@{1}",
    R6_REF + "^{/a{b}@{1}",
    R6_REF + "^{/a}^{/b}@{1}",
    R6_REF + "^{/a}~1@{1}",
]
# Real selectors (git consults the reflog, or the suffix cannot be stripped as a peel): all still refused at every site.
R15_HIDDEN_SELECTORS = [
    R6_REF + "^{/.*|[}]foo@{1}}^{}@{1}",     # Dot's valid search followed by a real selector
    R6_REF + "^{/[}]*foo@{1}}^{commit}@{1}",
    R6_REF + "^{commit}@{1}",
    R6_REF + "^{tree}@{1}",
    R6_REF + "^{/x}^{foo}@{1}",              # an unknown peel type stops the parse
    R6_REF + "^{/x}~1^{}@{1}",
    R6_REF + "@{1}^{/[}]foo}",               # a real selector BEFORE a search
]


def _r15_check_valid(tmp_path, expr, disk, tag):
    def fresh(site):
        sub = tmp_path / site
        sub.mkdir()
        return sub, _r10_search_repo(sub)

    sub, (repo, sha_a, sha_b) = fresh("currency")
    want = sha_a if disk == "a" else sha_b
    ok = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", expr + "^{commit}"], capture_output=True, text=True)
    assert ok.returncode == 0 and ok.stdout.strip() == want, (expr, ok.stdout, ok.stderr)
    cur = _r10_site(sub, repo, "currency", "'" + expr + "'", tag + "-cur", disk="'%s'\n" % disk)
    assert cur["status"] == "current" and cur["threw"] is False, (expr, cur)
    sub, (repo, sha_a, sha_b) = fresh("ratio")
    want = sha_a if disk == "a" else sha_b       # each site's repo has its own commit ids
    rat = _r10_site(sub, repo, "ratio", "'" + expr + "'", tag + "-ratio")
    assert rat.get("errorCode") in (None, "") and rat["sourceSha"] == want, (expr, rat)
    sub, (repo, sha_a, sha_b) = fresh("retire")
    ret = _r10_site(sub, repo, "retire", "'" + expr + "'", tag + "-ret", wt_sha=sha_a)
    _r15_assert_retired_exactly(ret, sha_a, expr)


@pytest.mark.parametrize("expr,disk", R15_VALID_SEARCHES)
def test_r15_a_valid_search_with_a_brace_in_a_character_class_resolves_in_git_and_at_every_site(tmp_path, expr, disk):
    _r15_check_valid(tmp_path, expr, disk, "r15-valid")


@pytest.mark.parametrize("expr", R15_HIDDEN_SELECTORS)
def test_r15_the_currency_guard_still_refuses_a_real_selector_after_a_bracketed_brace_search(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    doc = _r10_site(tmp_path, repo, "currency", "'" + expr + "'", "r15-cur", disk="'a'\n")
    assert doc["status"] == "refused-reflog" and doc["threw"] is True, (expr, doc)


@pytest.mark.parametrize("expr", R15_HIDDEN_SELECTORS)
def test_r15_the_ratio_guard_still_refuses_a_real_selector_after_a_bracketed_brace_search(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    doc = _r10_site(tmp_path, repo, "ratio", "'" + expr + "'", "r15-ratio")
    assert doc["errorCode"] == "ERROR_REF_REFLOG_REFUSED", (expr, doc)


@pytest.mark.parametrize("expr", R15_HIDDEN_SELECTORS)
def test_r15_the_retire_merge_gate_still_refuses_a_real_selector_after_a_bracketed_brace_search(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    doc = _r10_site(tmp_path, repo, "retire", "'" + expr + "'", "r15-ret", wt_sha=sha_a)
    assert doc["action"] == "kept" and doc["reason"].startswith("cannot-determine: merge target uses a reflog selector"), (expr, doc)


@pytest.mark.parametrize("expr", R15_SEARCH_TEXT_TAILS)
def test_r15_a_tail_git_reads_as_one_search_is_unresolved_not_a_reflog_refusal_at_every_site(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    probe = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", expr + "^{commit}"], capture_output=True, text=True)
    assert probe.returncode != 0 and probe.stdout.strip() == "", ("git itself must not resolve this tail", expr, probe.stdout)
    sub = tmp_path / "currency"; sub.mkdir()
    repo, sha_a, sha_b = _r9_repo(sub)
    cur = _r10_site(sub, repo, "currency", "'" + expr + "'", "r15-tail-cur", disk="'a'\n")
    assert cur["status"] == "unknown" and cur["threw"] is False, (expr, cur)
    sub = tmp_path / "ratio"; sub.mkdir()
    repo, sha_a, sha_b = _r9_repo(sub)
    rat = _r10_site(sub, repo, "ratio", "'" + expr + "'", "r15-tail-ratio")
    assert rat["errorCode"] == "ERROR_REF_UNRESOLVED" and rat["sourceSha"] == "", (expr, rat)
    sub = tmp_path / "retire"; sub.mkdir()
    repo, sha_a, sha_b = _r9_repo(sub)
    ret = _r10_site(sub, repo, "retire", "'" + expr + "'", "r15-tail-ret", wt_sha=sha_a)
    assert ret["action"] == "kept" and ret["reason"].startswith("cannot-determine: merge target ref missing"), (expr, ret)


# (suffix, left an `@{` => refused). Pure helper table, run through the real function text of each site.
R15_PEEL_TABLE = [
    ("@{1}", True), ("@{0}", True), ("@{-1}", True), ("@{u}", True), ("@{1}~1", True), ("~1@{1}", True),
    ("^{}@{1}", True), ("^{/s}^{}@{1}", True), ("^{/.*}^{}@{1}", True), ("^{/.*|a{1}x}^{}@{1}", True),
    ("^{/.*|[}]foo@{1}}^{}@{1}", True), ("^{commit}@{1}", True), ("^{tree}@{1}", True), ("^{/x}^{foo}@{1}", True),
    ("^{/x}~1^{}@{1}", True), ("@{1}^{/foo}", True), ("^{commit}^{}@{1}", True), ("^{/a}@{1}^{}@{1}", True),
    ("^{/.*|[}]foo@{1}}", False), ("^{/.*|a{1}foo@{1}}", False), ("^{/foo@{1}}", False), ("^{/[}]*foo@{1}}~0", False),
    ("^{/[^}]*foo@{1}}^{commit}", False), ("^{commit}^{/foo@{1}}", False), ("^{tree}^{/x}", False), ("^{/a}~1@{1}", False),
    ("^{/a}^{/b}@{1}", False), ("^{/a{b}@{1}", False), ("^{/.*}~1@{1}", False), ("^{/x|}@{1}}", False),
    ("~1", False), ("^", False), ("^2", False), ("^{}", False), ("^{object}~3^{blob}", False), ("~", False), ("", False),
    ("^{/a", False), ("^{", False), ("}", False), ("^{}}", False),
]


def _r15_peel_run(tmp_path, site_script, cases):
    inp = tmp_path / "peel-in.json"
    out = tmp_path / "peel-out.json"
    inp.write_text(json.dumps(cases), encoding="utf-8")
    harness = tmp_path / "peel-run.ps1"
    harness.write_text(
        "param($Script,$In,$Out)\n"
        "$t = [System.IO.File]::ReadAllText($Script); $b = $t.IndexOf('# r15-PEEL-BEGIN'); $e = $t.IndexOf('# r15-PEEL-END')\n"
        "if ($b -lt 0 -or $e -lt $b) { throw 'markers missing' }\n"
        "Invoke-Expression $t.Substring($b, $e - $b)\n"
        "$sw = [System.Diagnostics.Stopwatch]::StartNew()\n"
        "$r = foreach ($s in @(Get-Content -LiteralPath $In -Raw | ConvertFrom-Json)) { [bool]((Get-RevisionSuffixAfterPeel ([string]$s)) -match '@\\{') }\n"
        "[System.IO.File]::WriteAllText($Out, (@{ refused = @($r); ms = $sw.ElapsedMilliseconds } | ConvertTo-Json -Compress))\n",
        encoding="utf-8")
    run = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-File", str(harness), "-Script", str(site_script), "-In", str(inp), "-Out", str(out)],
                         text=True, capture_output=True)
    assert run.returncode == 0, run.stdout + run.stderr
    return json.loads(out.read_text(encoding="utf-8-sig"))


@pytest.mark.parametrize("site", ["assert-script-currency.ps1", "Test-ProductRatioGuard.ps1", "Retire-LaneWorktree.ps1"])
def test_r15_the_peel_helper_follows_gits_grammar_on_the_table_and_is_linear(tmp_path, site):
    # The `^{}` x 5000 and `~1` x 5000 tails are 15000 / 10000 characters; a quadratic rescan would take minutes, linear takes milliseconds.
    cases = [s for s, _ in R15_PEEL_TABLE] + ["^{}" * 5000, "~1" * 5000, "^{/a}" * 3000 + "@{1}", "^{}" * 5000 + "@{1}"]
    want = [w for _, w in R15_PEEL_TABLE] + [False, False, False, True]
    got = _r15_peel_run(tmp_path, COORD / site, cases)
    bad = [(c[:60], w, g) for c, w, g in zip(cases, want, got["refused"]) if w != g]
    assert not bad, (site, bad)
    assert got["ms"] < 10000, (site, got["ms"])


# --- r15 adversary A1 (cb45cce1; = the r14 pass-2 A2): the full-refname classifier is case-insensitive in PowerShell ------------------
# `-match '^refs/...'` also matches `REFS/` and `Refs/`, which routed them into `show-ref --verify` - a case-sensitive literal-prefix
# check - so a ref git resolves read as 'unknown' (currency, fail-OPEN), ERROR_REF_UNRESOLVED (ratio) or 'merge target ref missing'
# (retire). The reflog refusal keeps the case-insensitive classifier (a `REFS/x@{1}` must still be refused); only the EXACT-ref read
# (show-ref) is limited to a lowercase `refs/` base. A non-lowercase base goes down the r7 path: the whole input to rev-parse, once.
R15_CASED_REFS = [("REFS/remotes/fork/master", "b"), ("Refs/remotes/fork/master", "b"), ("REFS/remotes/fork/master~1", "a"), ("rEfS/remotes/fork/master^{commit}", "b")]
R15_CASED_REFLOG = ["REFS/remotes/fork/master@{1}", "Refs/remotes/fork/master@{0}", "REFS/remotes/fork/master^{}@{1}", "Refs/remotes/fork/master~1@{1}"]


def _r15_cased_ref_resolves_in_git(repo, expr, want):
    ok = subprocess.run(["git", "-C", str(repo), "rev-parse", "--verify", "--quiet", expr + "^{commit}"], capture_output=True, text=True)
    if ok.returncode != 0:
        pytest.skip("this filesystem does not resolve a REFS/ spelling of a loose ref: " + expr)
    assert ok.stdout.strip() == want, (expr, ok.stdout)


@pytest.mark.parametrize("expr,tip", R15_CASED_REFS)
def test_r15_a1_the_currency_guard_resolves_a_non_lowercase_refs_namespace_like_git(tmp_path, expr, tip):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    _r15_cased_ref_resolves_in_git(repo, expr, sha_b if tip == "b" else sha_a)
    # disk = A's blob: tip B reads 'stale' (and throws), ~1 = A reads 'current'. 'unknown' is the fail-open bug.
    doc = _r10_site(tmp_path, repo, "currency", "'" + expr + "'", "r15-a1-cur", disk="'a'\n")
    want = "stale" if tip == "b" else "current"
    assert doc["status"] == want and doc["threw"] is (tip == "b"), (expr, doc)


@pytest.mark.parametrize("expr,tip", R15_CASED_REFS)
def test_r15_a1_the_ratio_guard_resolves_a_non_lowercase_refs_namespace_like_git(tmp_path, expr, tip):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    _r15_cased_ref_resolves_in_git(repo, expr, sha_b if tip == "b" else sha_a)
    doc = _r10_site(tmp_path, repo, "ratio", "'" + expr + "'", "r15-a1-ratio")
    assert doc.get("errorCode") in (None, "") and doc["sourceSha"] == (sha_b if tip == "b" else sha_a), (expr, doc)


@pytest.mark.parametrize("expr,tip", R15_CASED_REFS)
def test_r15_a1_the_retire_merge_gate_resolves_a_non_lowercase_refs_namespace_like_git(tmp_path, expr, tip):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    _r15_cased_ref_resolves_in_git(repo, expr, sha_b if tip == "b" else sha_a)
    doc = _r10_site(tmp_path, repo, "retire", "'" + expr + "'", "r15-a1-ret", wt_sha=sha_a)    # A is an ancestor of B and of A
    assert doc["action"] == "would-retire" and doc["reason"] == "ok" and doc["workDir"] == doc["wt"] and doc["head"] == sha_a, (expr, doc)


@pytest.mark.parametrize("expr", R15_CASED_REFLOG)
def test_r15_a1_a_non_lowercase_refs_namespace_is_still_refused_when_it_carries_a_reflog_selector(tmp_path, expr):
    repo, sha_a, sha_b = _r9_repo(tmp_path)
    cur = _r10_site(tmp_path, repo, "currency", "'" + expr + "'", "r15-a1-reflog-cur", disk="'a'\n")
    assert cur["status"] == "refused-reflog" and cur["threw"] is True, (expr, cur)
    sub = tmp_path / "ratio"; sub.mkdir()
    repo, sha_a, sha_b = _r9_repo(sub)
    rat = _r10_site(sub, repo, "ratio", "'" + expr + "'", "r15-a1-reflog-ratio")
    assert rat["errorCode"] == "ERROR_REF_REFLOG_REFUSED", (expr, rat)
    sub = tmp_path / "retire"; sub.mkdir()
    repo, sha_a, sha_b = _r9_repo(sub)
    ret = _r10_site(sub, repo, "retire", "'" + expr + "'", "r15-a1-reflog-ret", wt_sha=sha_a)
    assert ret["action"] == "kept" and ret["reason"].startswith("cannot-determine: merge target uses a reflog selector"), (expr, ret)


def test_r15_the_three_peel_helper_copies_are_identical():
    def block(path):
        text = path.read_text(encoding="utf-8").replace("\r\n", "\n")
        b = text.index("# r15-PEEL-BEGIN")
        e = text.index("# r15-PEEL-END") + len("# r15-PEEL-END")
        assert text.count("# r15-PEEL-BEGIN") == 1 and text.count("# r15-PEEL-END") == 1, path
        return text[b:e]

    blocks = [block(COORD / n) for n in ("assert-script-currency.ps1", "Test-ProductRatioGuard.ps1", "Retire-LaneWorktree.ps1")]
    assert blocks[0] == blocks[1] == blocks[2], "the three Get-RevisionSuffixAfterPeel copies drifted apart"
    assert "function Get-RevisionSuffixAfterPeel" in blocks[0]
