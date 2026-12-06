"""Tests for tools/coordination/doctrine_outbox.py -- MLV-App's port of agent-bridge's doctrine
outbox. Every repository used here is a throwaway git repository built under pytest's tmp_path;
nothing touches the network or the real bus. Lives under tests/coordination/ because CI runs that
directory by name (.github/workflows/tests.yml, "Run coordination and self-healing guardrails");
a test file beside the tool would never be collected.

Named mutations (each turns the named test red, then is reverted):
  M1  drop one LAW4 pattern (e.g. "fleet run receipts")  -> test_law4_pattern_refuses[fleet run receipts]
  M2  make key_on_bus() return False                     -> test_key_on_bus_blocks_reappend_with_empty_ledger
  M3  make keyword advisories fail check-ledger          -> test_keyword_hits_are_advisory_never_failing
"""
from __future__ import annotations

import importlib.util
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location("doctrine_outbox", REPO_ROOT / "tools" / "coordination" / "doctrine_outbox.py")
ob = importlib.util.module_from_spec(_spec)
sys.modules["doctrine_outbox"] = ob
_spec.loader.exec_module(ob)

# HERMETIC AGAINST A GIT HOOK: a hook (the lane pre-push guard runs this file's card-validator tests from one) is started with GIT_DIR, GIT_WORK_TREE and
# GIT_INDEX_FILE exported for the repository being pushed; every fixture repository below is addressed with `git -C <tmp>`, which an inherited GIT_DIR overrides
# ("fatal: this operation must be run in a work tree"), so the tests failed only under the hook and the guard refused a push of a valid card (r13). The
# variables git itself reports as repository-local (`git rev-parse --local-env-vars`) are dropped for the duration of each TEST by the autouse fixture below, through
# monkeypatch, so they are restored afterwards: an import-time os.environ.pop (r13) also changed the environment of every OTHER module in the pytest session, even
# when -k deselected everything here (Grok G16a). The list is read once, here, without touching the environment; none of these is a setting the tests rely on.
# The fallback (used only when `git rev-parse --local-env-vars` cannot run) is that command's own 15-name report from git 2.56, so a failed probe does not leave GIT_CONFIG_COUNT and the rest (r23 advisory A1).
_GIT_LOCAL_ENV_VARS_FALLBACK = ("GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_CONFIG", "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT", "GIT_OBJECT_DIRECTORY", "GIT_DIR",
                                "GIT_WORK_TREE", "GIT_IMPLICIT_WORK_TREE", "GIT_GRAFT_FILE", "GIT_INDEX_FILE", "GIT_NO_REPLACE_OBJECTS", "GIT_REPLACE_REF_BASE",
                                "GIT_PREFIX", "GIT_SHALLOW_FILE", "GIT_COMMON_DIR")


def _read_git_local_env_vars() -> tuple[str, ...]:
    try:
        out = subprocess.run(["git", "rev-parse", "--local-env-vars"], capture_output=True, text=True, timeout=60, check=True).stdout.split()
    except (OSError, subprocess.SubprocessError):
        return _GIT_LOCAL_ENV_VARS_FALLBACK
    return tuple(out) or _GIT_LOCAL_ENV_VARS_FALLBACK


_GIT_LOCAL_ENV_VARS = _read_git_local_env_vars()


@pytest.fixture(autouse=True)
def _hermetic_git_environment(monkeypatch):
    for name in _GIT_LOCAL_ENV_VARS:
        monkeypatch.delenv(name, raising=False)

GIT_ID = ["-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "core.autocrlf=false", "-c", "core.safecrlf=false"]


def git(repo: Path, *args: str, env: dict[str, str] | None = None) -> str:
    result = subprocess.run(["git", "-C", str(repo), *GIT_ID, *args], capture_output=True, text=True,
                            env={**os.environ, **env} if env else None)
    assert result.returncode == 0, f"git {args} failed: {result.stderr}"
    return result.stdout.strip()


def git_raw(repo: Path, *args: str) -> bytes:
    result = subprocess.run(["git", "-C", str(repo), *args], capture_output=True)
    assert result.returncode == 0, f"git {args} failed: {result.stderr!r}"
    return result.stdout


def dated(seconds_ago: float) -> dict[str, str]:
    stamp = f"{int(time.time() - seconds_ago)} +0000"
    return {"GIT_AUTHOR_DATE": stamp, "GIT_COMMITTER_DATE": stamp}


# COST (CI-SHARD8-GUARDRAILS-COST-1): the bus and source fixtures below were rebuilt from scratch for every
# test -- eight to ten git processes each, about 0.1 s apiece on a hosted Windows runner -- and this file
# builds them for well over a hundred tests. Each distinct fixture is now built ONCE per pytest session by
# the original builder (`_build_bus` / `_build_source`, bodies unchanged) and every test gets its own
# private copy of that directory tree, so no test can see another's writes. The one absolute path a copy
# carries (the clone's `origin` url) is repointed at the copy's own bare repo.
_FIXTURE_TEMPLATES: dict = {}
_TEMPLATE_BASE: dict = {}


@pytest.fixture(scope="session", autouse=True)
def _fixture_template_base(tmp_path_factory):
    _TEMPLATE_BASE["dir"] = tmp_path_factory.getbasetemp()


def _fixture_template(key: tuple, build):
    """Build `key`'s fixture once under a fresh directory in the session's base temp dir, then reuse it."""
    if key not in _FIXTURE_TEMPLATES:
        _FIXTURE_TEMPLATES[key] = build(Path(tempfile.mkdtemp(prefix="outbox-fixture-template-", dir=_TEMPLATE_BASE["dir"])))
    return _FIXTURE_TEMPLATES[key]


def init_bus(tmp_path: Path, crlf_target: str | None = None, name: str = "bus",
             traps: str | None = None) -> tuple[Path, Path]:
    """A bare repo as the bus 'origin', and a clone of it as the bus working repo."""
    template_bare, template_clone = _fixture_template(
        ("bus", crlf_target, traps), lambda root: _build_bus(root, crlf_target, "bus", traps))
    bare = tmp_path / f"{name}-origin.git"
    clone = tmp_path / f"{name}-clone"
    shutil.copytree(template_bare, bare)
    shutil.copytree(template_clone, clone)
    git(clone, "remote", "set-url", "origin", str(bare))
    return bare, clone


def _build_bus(tmp_path: Path, crlf_target: str | None, name: str, traps: str | None) -> tuple[Path, Path]:
    bare = tmp_path / f"{name}-origin.git"
    clone = tmp_path / f"{name}-clone"
    subprocess.run(["git", "init", "--bare", "-b", "master", str(bare)], check=True, capture_output=True, text=True)
    subprocess.run(["git", "clone", str(bare), str(clone)], check=True, capture_output=True, text=True)
    # The root log files only: a project's cards file is created by its first card filing.
    seeded = [t for t in ob.TARGETS if "/" not in t]
    for target in seeded:
        content = f"# {target}\n\n"
        if target == "TRAPS.md" and traps is not None:
            content = traps
        if crlf_target == target:
            content = content.replace("\n", "\r\n")
        (clone / target).write_bytes(content.encode("utf-8"))
    git(clone, "add", *seeded)
    git(clone, "commit", "-m", "seed bus files")
    git(clone, "push", "origin", "HEAD:refs/heads/master")
    return bare, clone


def init_source(tmp_path: Path, name: str = "source", with_tool: bool = True) -> Path:
    """A small source repo on master. With the tool committed, as on a ref that has adopted it."""
    template = _fixture_template(("source", with_tool), lambda root: _build_source(root, "source", with_tool))
    src = tmp_path / name
    shutil.copytree(template, src)
    return src


def _build_source(tmp_path: Path, name: str, with_tool: bool) -> Path:
    src = tmp_path / name
    src.mkdir()
    subprocess.run(["git", "init", "-b", "master", str(src)], check=True, capture_output=True, text=True)
    (src / "README.md").write_text("fixture\n", encoding="utf-8")
    git(src, "add", "README.md")
    if with_tool:
        tool = src / ob.TOOL_REL
        tool.parent.mkdir(parents=True)
        tool.write_text("# stand-in for the tool at this ref\n", encoding="utf-8")
        git(src, "add", ob.TOOL_REL)
    git(src, "commit", "-m", "init")
    return src


def item_text(target: str = "TRAPS.md", kind: str = "trap", source_commit: str = "PENDING",
              ratified_by: str | None = None, published_as: str | None = None,
              body: str = "### Example finding\nBody text describing the finding.\n") -> str:
    front = f"target: {target}\nkind: {kind}\nsource_commit: {source_commit}\nlaw4: attested\n"
    if ratified_by:
        front += f"ratified_by: {ratified_by}\n"
    if published_as:
        front += f"published_as: {published_as}\n"
    return f"---\n{front}---\n{body}"


def add_item(src: Path, name: str, message: str | None = None, env: dict[str, str] | None = None, **kwargs) -> Path:
    item_dir = src / "doctrine-outbox"
    item_dir.mkdir(exist_ok=True)
    path = item_dir / name
    path.write_text(item_text(**kwargs), encoding="utf-8")
    git(src, "add", f"doctrine-outbox/{name}")
    git(src, "commit", "-m", message or f"add {name}", env=env)
    return path


# ---------- pinned runner identity ----------
#
# gather_deny_terms() reads socket.gethostname(), COMPUTERNAME, USERNAME, USER, USERPROFILE and
# HOME straight off the runner it executes on. Any test that reaches it -- directly, or through
# the CLI commands via ob.main() -- must not depend on this machine's real hostname or account
# name. This autouse fixture pins all six to fixed values that occur nowhere in the fixture
# bodies. A test that sets its own values afterward still wins.
PINNED_HOST = "outboxtestrunner"
PINNED_COMPUTERNAME = "OUTBOXTESTHOST"
PINNED_ACCOUNT = "outboxtestacct"
PINNED_USERPROFILE = f"C:\\Users\\{PINNED_ACCOUNT}"


@pytest.fixture(autouse=True)
def _pin_runner_identity(monkeypatch):
    monkeypatch.setattr(ob.socket, "gethostname", lambda: PINNED_HOST)
    monkeypatch.setenv("COMPUTERNAME", PINNED_COMPUTERNAME)
    monkeypatch.setenv("USERNAME", PINNED_ACCOUNT)
    monkeypatch.setenv("USER", PINNED_ACCOUNT)
    monkeypatch.setenv("USERPROFILE", PINNED_USERPROFILE)
    monkeypatch.setenv("HOME", PINNED_USERPROFILE)
    monkeypatch.delenv(ob.SUBJECT_LEDGER_ENV, raising=False)
    monkeypatch.delenv(ob.WATERMARK_ENV, raising=False)
    yield


# ---------- byte-compatibility with agent-bridge ----------

def test_key_and_block_are_byte_compatible_with_agent_bridge():
    # Golden vector computed from agent-bridge's own render_block (github/master bfc39bf) with
    # project "agent-bridge"; only the project word in the marker may differ here.
    item = {"meta": {"target": "TRAPS.md"}, "body": "### Golden entry\nBody line.\n"}
    commit = "0123456789abcdef0123456789abcdef01234567"
    key, block = ob.render_block(item, commit)
    assert key == "c6ae3711beb8bd2f"
    assert block == "### Golden entry\nBody line.\n<!-- outbox:c6ae3711beb8bd2f mlv-app:0123456789ab -->\n"
    assert ob.PROJECT == "mlv-app"


def test_default_ref_is_the_fork_master_tracking_ref_everywhere():
    assert ob.DEFAULT_REF == "refs/remotes/fork/master"
    parser = ob.build_parser()
    assert parser.parse_args(["debt"]).ref == ob.DEFAULT_REF
    assert parser.parse_args(["drain", "--bus", "x"]).ref == ob.DEFAULT_REF
    assert parser.parse_args(["check-commits"]).rev_range == f"{ob.DEFAULT_REF}..HEAD"


# ---------- parse / schema refusals ----------

def test_parse_item_no_front_matter():
    with pytest.raises(ob.Refusal) as excinfo:
        ob.parse_item("not front matter at all\n")
    assert excinfo.value.code == "ITEM_NO_FRONT_MATTER"


def test_parse_item_bad_target():
    with pytest.raises(ob.Refusal) as excinfo:
        ob.parse_item(item_text(target="NOTATARGET.md"))
    assert excinfo.value.code == "ITEM_BAD_TARGET"


def test_parse_item_rulings_without_ratified_by():
    with pytest.raises(ob.Refusal) as excinfo:
        ob.parse_item(item_text(target="RULINGS.md", kind="ruling"))
    assert excinfo.value.code == "ITEM_RULING_UNRATIFIED"


def test_parse_item_body_not_an_entry():
    with pytest.raises(ob.Refusal) as excinfo:
        ob.parse_item(item_text(body="not a heading at all\n"))
    assert excinfo.value.code == "ITEM_BODY_NOT_AN_ENTRY"


def test_parse_item_rulings_with_ratified_by_ok():
    item = ob.parse_item(item_text(target="RULINGS.md", kind="ruling", ratified_by="RULINGS.md#anchor"))
    assert item["meta"]["ratified_by"] == "RULINGS.md#anchor"


def test_parse_item_accepts_published_as_and_refuses_a_malformed_one():
    assert ob.parse_item(item_text(published_as="19545ca"))["meta"]["published_as"] == "19545ca"
    with pytest.raises(ob.Refusal) as excinfo:
        ob.parse_item(item_text(published_as="not-a-sha"))
    assert excinfo.value.code == "ITEM_BAD_PUBLISHED_AS"


# ---------- Law-4 screen ----------

# One sample per LAW4 class. Each must trip ITS OWN class first, so dropping a pattern from
# LAW4 turns exactly that parametrized case red (mutation M1).
LAW4_SAMPLES = {
    "email address": "### h\ncontact someone@example.com about it\n",
    "account/org uuid": "### h\nsession 123e4567-e89b-12d3-a456-426614174000 flagged\n",
    "lane wire path": "### h\nsee coordination/lanes/x for the wire\n",
    "HUB heartbeat": "### h\nread HUB.md first\n",
    "owner transcript store": "### h\nit lives in loops.json today\n",
    "bearer/API token": "### h\nheader Bearer abcdefghijklmnopqrstuvwxyz was sent\n",
    "owner state dir": "### h\nfiles under state/ were read\n",
    "dead-man floor surface": "### h\nsee coordination/deadman/ for it\n",
    "user home path": "### h\nfound at C:\\Users\\someacct\\notes.txt during review\n",
    "board private state dir": "### h\nnotes under .claude-state/tmp were read\n",
    "subject ledger": "### h\nthe subject-ledger records it\n",
    "fleet run receipts": "### h\nreceipts sit in fleet-runs today\n",
    "hub write-ahead log": "### h\nthe HUB_RUN_WAL tail says so\n",
    "dual-lane ledger": "### h\nthe dual-lane board says so\n",
    "GPU host name": "### h\nreproduced on Ultra-Magnus overnight\n",
}


def test_every_law4_class_has_a_sample():
    assert {name for name, _rx in ob.LAW4} == set(LAW4_SAMPLES)


@pytest.mark.parametrize("name", list(LAW4_SAMPLES))
def test_law4_pattern_refuses(name):
    with pytest.raises(ob.Refusal) as excinfo:
        ob.screen_law4(LAW4_SAMPLES[name])
    assert excinfo.value.code == "LAW4_REFUSED"
    assert name in excinfo.value.detail, f"the sample tripped a different class: {excinfo.value.detail}"


def test_law4_lets_an_ordinary_entry_through():
    ob.screen_law4("### Piped make masks a missing toolchain\nThe pipeline exit status is tail's.\n")


def test_law4_over_cap():
    with pytest.raises(ob.Refusal) as excinfo:
        ob.screen_law4("### h\n" + "word " * 500)
    assert excinfo.value.code == "LAW4_OVER_CAP"


def test_screen_law4_host_and_account_name_refused_without_echo(monkeypatch):
    monkeypatch.setattr(ob.socket, "gethostname", lambda: "secrethostname")
    monkeypatch.setenv("COMPUTERNAME", "SECRETHOSTNAME")
    monkeypatch.setenv("USERNAME", "secretacct")
    monkeypatch.setenv("USER", "secretacct")
    monkeypatch.delenv("USERPROFILE", raising=False)
    monkeypatch.delenv("HOME", raising=False)

    terms = ob.gather_deny_terms(None)
    lowered = {value.lower() for _cls, value in terms}
    assert "secrethostname" in lowered
    assert "secretacct" in lowered

    with pytest.raises(ob.Refusal) as host_exc:
        ob.screen_law4("### heading\nreported from secrethostname during the run\n", terms)
    assert host_exc.value.code == "LAW4_REFUSED"
    assert "secrethostname" not in str(host_exc.value).lower()

    with pytest.raises(ob.Refusal) as acct_exc:
        ob.screen_law4("### heading\nrun by secretacct this morning\n", terms)
    assert "secretacct" not in str(acct_exc.value).lower()


def test_screen_law4_deny_file_name_refused_without_echo(tmp_path):
    deny_file = tmp_path / "deny-names.txt"
    deny_file.write_text("ProjectCodename\n", encoding="utf-8")
    terms = ob.gather_deny_terms(deny_file)
    assert ("deny-list name", "ProjectCodename") in terms
    with pytest.raises(ob.Refusal) as excinfo:
        ob.screen_law4("### heading\nthe ProjectCodename effort continues\n", terms)
    assert excinfo.value.code == "LAW4_REFUSED"
    assert "projectcodename" not in str(excinfo.value).lower()


def test_gather_deny_terms_refuses_short_host_or_account(monkeypatch):
    # A name shorter than 3 characters is unscreenable: refuse fail-closed, never drop it.
    monkeypatch.setattr(ob.socket, "gethostname", lambda: "ab")
    monkeypatch.delenv("COMPUTERNAME", raising=False)
    monkeypatch.setenv("USERNAME", "ab")
    monkeypatch.delenv("USER", raising=False)
    monkeypatch.delenv("USERPROFILE", raising=False)
    monkeypatch.delenv("HOME", raising=False)
    with pytest.raises(ob.Refusal) as excinfo:
        ob.gather_deny_terms(None)
    assert excinfo.value.code == "SHORT_IDENTITY_UNSCREENABLE"
    assert "ab" not in str(excinfo.value)


def test_gather_deny_terms_refuses_short_deny_file_entry(monkeypatch, tmp_path):
    monkeypatch.setattr(ob.socket, "gethostname", lambda: "a-perfectly-normal-hostname")
    monkeypatch.delenv("COMPUTERNAME", raising=False)
    monkeypatch.setenv("USERNAME", "normalaccountname")
    monkeypatch.delenv("USER", raising=False)
    monkeypatch.delenv("USERPROFILE", raising=False)
    monkeypatch.delenv("HOME", raising=False)
    deny_file = tmp_path / "deny.txt"
    deny_file.write_text("xy\n", encoding="utf-8")
    with pytest.raises(ob.Refusal) as excinfo:
        ob.gather_deny_terms(deny_file)
    assert excinfo.value.code == "SHORT_IDENTITY_UNSCREENABLE"
    assert "xy" not in str(excinfo.value)


def test_underscore_adjacency_is_caught():
    terms = [("account name", "secretacct")]
    with pytest.raises(ob.Refusal):
        ob.screen_law4("### heading\nfound in secretacct_dump.log during review\n", terms)
    with pytest.raises(ob.Refusal):
        ob.screen_law4("### heading\nfound in state_secretacct_dump during review\n", terms)


# ---------- drain: dry run and push ----------

def test_dry_run_drain_pushes_nothing(tmp_path):
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"

    before = git(bare, "rev-parse", "master")
    report = ob.drain(src, clone, "HEAD", ledger, [], push=False)
    after = git(bare, "rev-parse", "master")

    assert before == after
    assert report["pushed"] is False
    assert report["published"] == []
    assert len(report.get("would_push", [])) == 1
    assert not ledger.exists()


def test_push_drain_appends_exactly_one_block_and_proves_it_with_ls_remote(tmp_path):
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"
    old_bytes = git_raw(clone, "show", "origin/master:TRAPS.md")

    report = ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert report["pushed"] is True
    assert len(report["published"]) == 1
    key = report["published"][0]["key"]
    remote_sha = git(clone, "ls-remote", "origin", "refs/heads/master").split()[0]
    assert remote_sha == report["commit"] == git(bare, "rev-parse", "master")

    new_bytes = git_raw(clone, "show", f"{remote_sha}:TRAPS.md")
    assert new_bytes.startswith(old_bytes)
    assert f"<!-- outbox:{key} mlv-app:".encode("utf-8") in new_bytes
    assert new_bytes.count(f"outbox:{key}".encode("utf-8")) == 1

    rows = [json.loads(line) for line in ledger.read_text(encoding="utf-8").splitlines() if line.strip()]
    assert len(rows) == 1
    assert rows[0]["key"] == key and rows[0]["target"] == "TRAPS.md" and rows[0]["item"] == "20260925-example"


def test_second_drain_is_idempotent(tmp_path):
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"

    first = ob.drain(src, clone, "HEAD", ledger, [], push=True)
    master_after_first = git(bare, "rev-parse", "master")
    second = ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert first["pushed"] is True
    assert second["published"] == [] and second["pushed"] is False
    assert git(bare, "rev-parse", "master") == master_after_first
    assert len([line for line in ledger.read_text(encoding="utf-8").splitlines() if line.strip()]) == 1


def test_key_on_bus_blocks_reappend_with_empty_ledger(tmp_path):
    """M2. The sent ledger is per machine and can be lost (new clone, machine move). The marker
    on the fetched bus tip is then the ONLY thing standing between a rerun and a duplicate."""
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    first = ob.drain(src, clone, "HEAD", tmp_path / "sent-a.jsonl", [], push=True)
    assert first["pushed"] is True
    master_after_first = git(bare, "rev-parse", "master")

    fresh_clone = tmp_path / "bus-fresh-clone"
    subprocess.run(["git", "clone", str(bare), str(fresh_clone)], check=True, capture_output=True, text=True)
    lost_ledger = tmp_path / "sent-lost.jsonl"
    second = ob.drain(src, fresh_clone, "HEAD", lost_ledger, [], push=True)

    assert second["published"] == [] and second["pushed"] is False
    assert [a["via"] for a in second["already_sent"]] == ["bus_tip"]
    assert git(bare, "rev-parse", "master") == master_after_first
    assert git_raw(fresh_clone, "show", "origin/master:TRAPS.md").count(b"outbox:") == 1


def test_crlf_target_stays_crlf_conformant(tmp_path):
    bare, clone = init_bus(tmp_path, crlf_target="TRAPS.md")
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    new_bytes = git_raw(clone, "show", f"{report['commit']}:TRAPS.md")

    assert b"\r\n" in new_bytes
    assert b"\n" not in new_bytes.replace(b"\r\n", b""), "a bare LF was introduced into a CRLF file"


@pytest.mark.parametrize("tail,label", [
    ("### Old entry\nold body", "no-trailing-newline"),
    ("### Old entry\nold body\n", "single-newline"),
    ("### Old entry\nold body\n\n", "already-blank-line"),
])
def test_drain_puts_a_blank_line_before_every_appended_block(tmp_path, tail, label):
    # The live bus TRAPS.md has a tip that ends without a blank line before the next heading.
    bare, clone = init_bus(tmp_path, traps="# TRAPS\n\n" + tail)
    src = init_source(tmp_path)
    add_item(src, "20260925-first.md", body="### First finding\nfirst body\n")
    add_item(src, "20260925-second.md", body="### Second finding\nsecond body\n")
    old_bytes = git_raw(clone, "show", "origin/master:TRAPS.md")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    new_text = git_raw(clone, "show", f"{report['commit']}:TRAPS.md").decode("utf-8")

    assert new_text.encode("utf-8").startswith(old_bytes), label
    assert "old body\n\n### First finding" in new_text, label
    assert new_text.count("old body\n\n\n") == 0, "a blank line was doubled"
    assert "-->\n\n### Second finding" in new_text, "consecutive blocks must be separated too"


def test_drain_blank_line_separator_in_a_crlf_target(tmp_path):
    bare, clone = init_bus(tmp_path, crlf_target="TRAPS.md", traps="# TRAPS\n\n### Old entry\nold body\n")
    src = init_source(tmp_path)
    add_item(src, "20260925-first.md", body="### First finding\nfirst body\n")
    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    new_bytes = git_raw(clone, "show", f"{report['commit']}:TRAPS.md")
    assert b"old body\r\n\r\n### First finding" in new_bytes


def test_non_fast_forward_race_retries_from_scratch(tmp_path, monkeypatch):
    bare, clone = init_bus(tmp_path)
    competitor = tmp_path / "competitor-clone"
    subprocess.run(["git", "clone", str(bare), str(competitor)], check=True, capture_output=True, text=True)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")

    original_make_worktree = ob.make_temp_worktree
    calls = {"n": 0}

    def racing_make_worktree(bus_repo, tip):
        calls["n"] += 1
        if calls["n"] == 1:
            current = (competitor / "TRAPS.md").read_bytes()
            addition = b"### Competitor entry\ncompetitor body\n<!-- outbox:cccccccccccccccc other:0123456789ab -->\n"
            (competitor / "TRAPS.md").write_bytes(current + addition)
            git(competitor, "add", "TRAPS.md")
            git(competitor, "commit", "-m", "competing outbox entry")
            git(competitor, "push", "origin", "HEAD:refs/heads/master")
        return original_make_worktree(bus_repo, tip)

    monkeypatch.setattr(ob, "make_temp_worktree", racing_make_worktree)
    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert calls["n"] >= 2
    assert report["pushed"] is True
    final_bytes = git_raw(clone, "show", f"{report['commit']}:TRAPS.md")
    assert b"outbox:cccccccccccccccc" in final_bytes, "the competitor's entry was overwritten"
    assert final_bytes.count(b"outbox:") == 2


def test_filename_deny_term_refused_before_any_commit(tmp_path):
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-secretacct-incident.md")
    ledger = tmp_path / "sent.jsonl"
    before = git(bare, "rev-parse", "master")

    report = ob.drain(src, clone, "HEAD", ledger, [("account name", "secretacct")], push=True)

    assert git(bare, "rev-parse", "master") == before
    assert report["published"] == [] and report["pushed"] is False
    assert any(r["code"] == "LAW4_REFUSED" for r in report["refused"])
    assert not ledger.exists()


def test_commit_author_and_committer_are_pinned_not_ambient(tmp_path):
    bare, clone = init_bus(tmp_path)
    subprocess.run(["git", "-C", str(clone), "config", "user.name", "Personal Name"], check=True, capture_output=True, text=True)
    subprocess.run(["git", "-C", str(clone), "config", "user.email", "personal@example.com"], check=True, capture_output=True, text=True)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    fmt = git(clone, "show", "-s", "--format=%an <%ae>|%cn <%ce>", report["commit"])
    who = f"{ob.OUTBOX_IDENTITY_NAME} <{ob.OUTBOX_IDENTITY_EMAIL}>"
    assert fmt == f"{who}|{who}"


def test_prefix_broken_by_clean_filter_refuses_push(tmp_path):
    """A clean filter that mangles the leading bytes of the target must be caught AFTER the
    commit, comparing committed blobs -- the in-memory concatenation cannot see this."""
    bare, clone = init_bus(tmp_path)
    (clone / ".gitattributes").write_text("TRAPS.md filter=corrupt\n", encoding="utf-8")
    git(clone, "add", ".gitattributes")
    git(clone, "commit", "-m", "seed a corrupting clean filter attribute for TRAPS.md")
    git(clone, "push", "origin", "HEAD:refs/heads/master")
    filter_script = tmp_path / "corrupt_filter.py"
    filter_script.write_text("import sys\ndata = sys.stdin.buffer.read()\nsys.stdout.buffer.write(data[1:] if data else data)\n", encoding="utf-8")
    subprocess.run(["git", "-C", str(clone), "config", "filter.corrupt.clean", f'"{sys.executable}" "{filter_script}"'],
                   check=True, capture_output=True, text=True)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"
    before = git(bare, "rev-parse", "master")

    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert excinfo.value.code == "PREFIX_BROKEN"
    assert git(bare, "rev-parse", "master") == before
    assert not ledger.exists() or ledger.read_text(encoding="utf-8").strip() == ""


# ---------- published_as: hand-written bus entries are never re-appended ----------

def _bus_with_hand_entry(tmp_path):
    """A bus whose TRAPS.md already carries an entry written by hand (no outbox marker), then a
    later commit so that entry's sha is an ancestor of the tip and not the tip itself."""
    bare, clone = init_bus(tmp_path)
    hand = "### Hand written finding\nwritten by hand, no marker\n"
    traps = (clone / "TRAPS.md").read_text(encoding="utf-8")
    (clone / "TRAPS.md").write_text(traps + hand, encoding="utf-8")
    git(clone, "add", "TRAPS.md")
    git(clone, "commit", "-m", "hand entry")
    hand_sha = git(clone, "rev-parse", "HEAD")
    (clone / "RECEIPTS.md").write_text("# RECEIPTS.md\n\nlater unrelated commit\n", encoding="utf-8")
    git(clone, "add", "RECEIPTS.md")
    git(clone, "commit", "-m", "later commit")
    git(clone, "push", "origin", "HEAD:refs/heads/master")
    return bare, hand_sha


def test_published_as_item_is_skipped_on_a_fresh_clone_with_an_empty_ledger(tmp_path):
    bare, hand_sha = _bus_with_hand_entry(tmp_path)
    fresh_clone = tmp_path / "bus-fresh-clone"
    subprocess.run(["git", "clone", str(bare), str(fresh_clone)], check=True, capture_output=True, text=True)
    src = init_source(tmp_path)
    add_item(src, "20260928-hand-written.md", published_as=hand_sha[:12],
             body="### Hand written finding\nwritten by hand, no marker\n")
    before = git(bare, "rev-parse", "master")
    ledger = tmp_path / "never-existed.jsonl"

    report = ob.drain(src, fresh_clone, "HEAD", ledger, [], push=True)

    assert git(bare, "rev-parse", "master") == before, "a hand-published entry was appended a second time"
    assert report["published"] == [] and report["pushed"] is False and report["refused"] == []
    assert [a["via"] for a in report["already_sent"]] == ["published_as"]
    assert not ledger.exists()


@pytest.mark.parametrize("claim,heading,why", [
    ("deadbeefdead", "### Hand written finding", "not an ancestor"),
    (None, "### A different heading entirely", "heading"),
])
def test_unverifiable_published_as_claim_is_refused_and_never_appended(tmp_path, claim, heading, why):
    bare, hand_sha = _bus_with_hand_entry(tmp_path)
    clone = tmp_path / "bus-drain-clone"
    subprocess.run(["git", "clone", str(bare), str(clone)], check=True, capture_output=True, text=True)
    src = init_source(tmp_path)
    add_item(src, "20260928-hand-written.md", published_as=claim or hand_sha[:12], body=f"{heading}\nbody\n")
    before = git(bare, "rev-parse", "master")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert git(bare, "rev-parse", "master") == before
    assert report["published"] == []
    assert [r["code"] for r in report["refused"]] == ["PUBLISHED_AS_UNVERIFIED"]
    assert why in report["refused"][0]["detail"]


# ---------- ref, not HEAD: a checkout on a peer branch ----------

def _fork_checkout(tmp_path):
    """MLV-App's shape: remote `fork` holds master; the work clone sits on a peer branch that
    carries an extra item master does not have."""
    fork_bare = tmp_path / "fork.git"
    subprocess.run(["git", "init", "--bare", "-b", "master", str(fork_bare)], check=True, capture_output=True, text=True)
    wc = init_source(tmp_path, "wc")
    add_item(wc, "20260925-on-master.md", body="### On master\nbody\n")
    git(wc, "remote", "add", "fork", str(fork_bare))
    git(wc, "push", "fork", "master")
    git(wc, "checkout", "-b", "peer/other-lane")
    add_item(wc, "20260926-peer-only.md", body="### Peer only\nbody\n")
    return wc


def test_debt_reads_fork_master_not_the_checked_out_peer_branch(tmp_path, capsys):
    wc = _fork_checkout(tmp_path)
    assert ob.main(["--repo", str(wc), "debt", "--ledger", str(tmp_path / "s.jsonl"), "--json"]) == 1
    out = json.loads(capsys.readouterr().out)
    assert out["ref"] == "refs/remotes/fork/master"
    assert [i["path"] for i in out["items"]] == ["doctrine-outbox/20260925-on-master.md"]


def test_debt_json_reports_ok_when_the_ledger_covers_the_ref(tmp_path, capsys):
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"
    key = ob.idempotency_key(git(src, "rev-parse", "HEAD"), "TRAPS.md", "### Example finding\nBody text describing the finding.\n")
    ob.append_ledger_rows(ledger, [{"key": key}])
    assert ob.main(["--repo", str(src), "debt", "--ref", "master", "--ledger", str(ledger), "--json"]) == 0
    assert json.loads(capsys.readouterr().out)["status"] == "OK"


def test_debt_is_unknown_never_zero_when_the_ref_lacks_the_tool(tmp_path, capsys):
    src = init_source(tmp_path, with_tool=False)
    add_item(src, "20260925-example.md")
    code = ob.main(["--repo", str(src), "debt", "--ref", "master", "--ledger", str(tmp_path / "s.jsonl")])
    out = capsys.readouterr().out
    assert code == 2
    assert "UNKNOWN" in out and "TOOL_ABSENT_AT_REF" in out
    assert "no unsent" not in out


def test_debt_is_unknown_when_the_ref_lacks_the_items_directory(tmp_path, capsys):
    src = init_source(tmp_path)
    code = ob.main(["--repo", str(src), "debt", "--ref", "master", "--json"])
    out = json.loads(capsys.readouterr().out)
    assert code == 2 and out["status"] == "UNKNOWN" and out["code"] == "TOOL_ABSENT_AT_REF"
    assert "doctrine-outbox/" in out["detail"]


def test_debt_is_unknown_when_the_default_ref_does_not_resolve(tmp_path, capsys):
    src = init_source(tmp_path)  # no `fork` remote: refs/remotes/fork/master does not exist
    add_item(src, "20260925-example.md")
    code = ob.main(["--repo", str(src), "debt", "--json"])
    out = json.loads(capsys.readouterr().out)
    assert code == 2 and out["code"] == "REF_UNRESOLVED"


def test_drain_refuses_a_ref_without_the_tool_and_pushes_nothing(tmp_path, capsys):
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path, with_tool=False)
    add_item(src, "20260925-example.md")
    before = git(bare, "rev-parse", "master")
    code = ob.main(["--repo", str(src), "drain", "--bus", str(clone), "--ref", "master", "--push",
                    "--ledger", str(tmp_path / "s.jsonl")])
    assert code == 2
    assert "TOOL_ABSENT_AT_REF" in capsys.readouterr().err
    assert git(bare, "rev-parse", "master") == before


def test_debt_with_a_bus_sees_a_marker_the_ledger_never_recorded(tmp_path, capsys):
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ob.drain(src, clone, "HEAD", tmp_path / "a.jsonl", [], push=True)
    args = ["--repo", str(src), "debt", "--ref", "master", "--ledger", str(tmp_path / "lost.jsonl")]
    assert ob.main(args) == 1  # without the bus, the lost ledger reads as debt
    capsys.readouterr()
    assert ob.main([*args, "--bus", str(clone)]) == 0


# ---------- committed-bytes-only visibility ----------

def test_working_tree_only_item_is_invisible(tmp_path):
    src = init_source(tmp_path)
    item_dir = src / "doctrine-outbox"
    item_dir.mkdir()
    (item_dir / "README.md").write_text("# doctrine-outbox\n", encoding="utf-8")
    git(src, "add", "doctrine-outbox/README.md")
    git(src, "commit", "-m", "readme")
    (item_dir / "20260925-uncommitted.md").write_text(item_text(), encoding="utf-8")
    assert ob.load_outbox_items(src, "HEAD") == []
    assert ob.main(["--repo", str(src), "debt", "--ref", "HEAD", "--ledger", str(tmp_path / "s.jsonl")]) == 0


def test_readme_in_outbox_dir_is_not_an_item(tmp_path):
    src = init_source(tmp_path)
    (src / "doctrine-outbox").mkdir()
    (src / "doctrine-outbox" / "README.md").write_text("# doctrine-outbox\n", encoding="utf-8")
    git(src, "add", "doctrine-outbox/README.md")
    git(src, "commit", "-m", "add readme")
    assert ob.load_outbox_items(src, "HEAD") == []


def test_pending_source_commit_resolves_to_adding_commit(tmp_path):
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    adding_commit = git(src, "rev-parse", "HEAD")
    items = ob.load_outbox_items(src, "HEAD")
    assert len(items) == 1 and items[0]["source_commit"] == adding_commit


def test_debt_command_respects_ledger(tmp_path):
    src = init_source(tmp_path)
    item = add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"
    argv = ["--repo", str(src), "debt", "--ref", "HEAD", "--ledger", str(ledger)]
    assert ob.main(argv) == 1
    parsed = ob.parse_item(item.read_text(encoding="utf-8"))
    key = ob.idempotency_key(git(src, "rev-parse", "HEAD"), parsed["meta"]["target"], parsed["body"])
    ob.append_ledger_rows(ledger, [{"key": key, "target": "TRAPS.md", "item": "20260925-example"}])
    assert ob.main(argv) == 0


# ---------- debt age: from the merge into the ref, not the branch commit ----------

def _merged_item_repo(tmp_path, branch_age_s: float, merge_age_s: float):
    src = init_source(tmp_path)
    git(src, "checkout", "-b", "feature")
    add_item(src, "20260925-example.md", env=dated(branch_age_s))
    git(src, "checkout", "master")
    git(src, "merge", "--no-ff", "feature", "-m", "Merge pull request #1 from feature", env=dated(merge_age_s))
    return src


def test_debt_age_counts_from_the_merge_not_the_branch_commit(tmp_path):
    day = 86400
    src = _merged_item_repo(tmp_path, branch_age_s=5 * day, merge_age_s=2 * 3600)
    result = ob.compute_debt(src, "master", tmp_path / "s.jsonl")
    assert result["count"] == 1
    assert 1.5 < result["oldest_age_hours"] < 3, "age must be ~2h since the merge, not ~120h since the branch commit"
    assert result["stale_over_24h"] is False


def test_debt_older_than_24h_since_the_merge_is_stale(tmp_path):
    day = 86400
    src = _merged_item_repo(tmp_path, branch_age_s=6 * day, merge_age_s=3 * day)
    result = ob.compute_debt(src, "master", tmp_path / "s.jsonl")
    assert 70 < result["oldest_age_hours"] < 74
    assert result["stale_over_24h"] is True


def test_debt_age_of_a_direct_first_parent_commit_is_its_own_time(tmp_path):
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md", env=dated(30 * 3600))
    result = ob.compute_debt(src, "master", tmp_path / "s.jsonl")
    assert 29 < result["oldest_age_hours"] < 31 and result["stale_over_24h"] is True


# ---------- check-ledger: structured findings need a disposition ----------

LEDGER_TEXT = """# Subject ledger

## SUBJECT 1
A hub error, disclosed; the root cause was a TRAP in the launcher. See KF-9 above.

## KERNEL FINDINGS from this attempt (file to the bus at the next seam)

- **KF-1 -- first finding.** It happened.
  Doctrine-Export: outbox 20260929-first-finding.md
- **KF-2 -- second finding.** It also happened.

## SUBJECT 2
Finding: KF-3 tagged outside any section
Doctrine-Export: none the fix is product internal only
"""


def _ledger(tmp_path, text: str = LEDGER_TEXT) -> Path:
    path = tmp_path / "subject-ledger.md"
    path.write_bytes(text.encode("utf-8"))
    return path


def test_check_ledger_flags_only_the_undisposed_finding(tmp_path):
    code, lines = ob.check_ledger(_ledger(tmp_path), tmp_path / "wm.json")
    text = "\n".join(lines)
    assert code == 1
    assert "UNDISPOSED KF-2" in text
    assert "UNDISPOSED KF-1" not in text and "UNDISPOSED KF-3" not in text
    assert "3 finding(s)" in text and "1 undisposed" in text


def test_check_ledger_ignores_a_kf_mentioned_mid_line(tmp_path):
    code, lines = ob.check_ledger(_ledger(tmp_path), tmp_path / "wm.json")
    assert "KF-9" not in "\n".join(lines)


def test_keyword_hits_are_advisory_never_failing(tmp_path):
    """M3. 'hub error', 'root cause' and 'TRAP' say "look here"; only a structured finding gate fails."""
    ledger = _ledger(tmp_path, "# L\n\n## S\nHub error, disclosed. Root cause found. A TRAP.\n")
    code, lines = ob.check_ledger(ledger, tmp_path / "wm.json")
    text = "\n".join(lines)
    assert code == 0, text
    assert text.count("ADVISORY") == 1
    disposed = _ledger(tmp_path, LEDGER_TEXT.replace("It also happened.\n", "It also happened.\n  Doctrine-Export: none nothing fleet relevant here\n"))
    code, lines = ob.check_ledger(disposed, tmp_path / "wm.json")
    assert code == 0, "\n".join(lines)
    assert "ADVISORY" in "\n".join(lines)


@pytest.mark.parametrize("line,why", [
    ("Doctrine-Export: none n/a", "DISPOSITION_NONE_NEEDS_REASON_OF_4_WORDS"),
    ("Doctrine-Export: none", "DISPOSITION_NONE_NEEDS_REASON_OF_4_WORDS"),
    ("Doctrine-Export: outbox", "DISPOSITION_OUTBOX_NEEDS_ITEM_FILE"),
    ("Doctrine-Export: outbox somefile", "DISPOSITION_OUTBOX_NEEDS_ITEM_FILE"),
])
def test_a_weak_or_malformed_disposition_does_not_count(tmp_path, line, why):
    ledger = _ledger(tmp_path, f"## KERNEL FINDINGS\n\n- **KF-1 -- f.** x\n  {line}\n")
    code, lines = ob.check_ledger(ledger, tmp_path / "wm.json")
    assert code == 1 and why in "\n".join(lines)


def test_a_disposition_before_the_finding_or_after_the_next_one_does_not_count(tmp_path):
    ledger = _ledger(tmp_path, "## KERNEL FINDINGS\n\nDoctrine-Export: none stray line before any finding\n"
                               "- **KF-1 -- a.** x\n- **KF-2 -- b.** y\n  Doctrine-Export: none belongs to the second one only\n")
    code, lines = ob.check_ledger(ledger, tmp_path / "wm.json")
    text = "\n".join(lines)
    assert code == 1 and "UNDISPOSED KF-1" in text and "UNDISPOSED KF-2" not in text


def test_a_heading_ends_a_findings_span(tmp_path):
    ledger = _ledger(tmp_path, "## KERNEL FINDINGS\n- **KF-1 -- a.** x\n## NEXT\nDoctrine-Export: none but this is under another heading\n")
    code, _lines = ob.check_ledger(ledger, tmp_path / "wm.json")
    assert code == 1


def test_check_ledger_is_unknown_when_the_ledger_is_missing(tmp_path):
    code, lines = ob.check_ledger(tmp_path / "nope.md", tmp_path / "wm.json")
    assert code == 2 and "UNKNOWN" in lines[0]


def test_watermark_advances_only_on_disposition_and_detects_a_rewrite(tmp_path):
    ledger, wm = _ledger(tmp_path), tmp_path / "wm.json"
    code, lines = ob.check_ledger(ledger, wm, advance=True)
    assert code == 1
    stop = json.loads(wm.read_text(encoding="utf-8"))["offset"]
    data = ledger.read_bytes()
    assert data[stop:].startswith(b"- **KF-2"), "watermark must stop AT the first undisposed finding"

    # Dispose KF-2 (appended after its line): the next run advances to the end.
    ledger.write_bytes(data.replace(b"It also happened.\n", b"It also happened.\n  Doctrine-Export: none nothing fleet relevant here\n"))
    code, lines = ob.check_ledger(ledger, wm, advance=True)
    assert code == 0
    assert json.loads(wm.read_text(encoding="utf-8"))["offset"] == len(ledger.read_bytes())

    # A new undisposed finding after the watermark is the only thing reported.
    ledger.write_bytes(ledger.read_bytes() + b"\nFinding: KF-4 a brand new one\n")
    code, lines = ob.check_ledger(ledger, wm)
    text = "\n".join(lines)
    assert code == 1 and "UNDISPOSED KF-4" in text and "1 finding(s)" in text

    # Rewriting history under the watermark is detected and the scan restarts from 0.
    ledger.write_bytes(ledger.read_bytes().replace(b"# Subject ledger", b"# Subject LEDGER"))
    code, lines = ob.check_ledger(ledger, wm)
    assert "WATERMARK_PREFIX_MISMATCH" in "\n".join(lines)
    assert "4 finding(s)" in "\n".join(lines)


def test_check_ledger_without_advance_never_writes_the_watermark(tmp_path):
    ob.check_ledger(_ledger(tmp_path), tmp_path / "wm.json")
    assert not (tmp_path / "wm.json").exists()


def test_baseline_explicitly_waives_history_and_says_how_much(tmp_path):
    ledger, wm = _ledger(tmp_path), tmp_path / "wm.json"
    code, lines = ob.check_ledger(ledger, wm, baseline=True)
    assert code == 0 and "1 undisposed historical finding(s) explicitly waived" in lines[0]
    code, lines = ob.check_ledger(ledger, wm)
    assert code == 0 and "0 finding(s)" in "\n".join(lines)


def test_advance_stops_at_the_last_complete_line(tmp_path):
    ledger, wm = _ledger(tmp_path, "## S\nplain text\nhalf a li"), tmp_path / "wm.json"
    ob.check_ledger(ledger, wm, advance=True)
    assert json.loads(wm.read_text(encoding="utf-8"))["offset"] == len(b"## S\nplain text\n")


def test_check_ledger_cli_path_precedence_flag_over_env_over_default(tmp_path, monkeypatch, capsys):
    env_ledger = tmp_path / "env.md"
    env_ledger.write_text("## KERNEL FINDINGS\n- **KF-7 -- env.** x\n", encoding="utf-8")
    flag_ledger = tmp_path / "flag.md"
    flag_ledger.write_text("# nothing\n", encoding="utf-8")
    wm = tmp_path / "wm.json"
    monkeypatch.setenv(ob.SUBJECT_LEDGER_ENV, str(env_ledger))
    assert ob.main(["--repo", str(tmp_path), "check-ledger", "--watermark", str(wm)]) == 1
    assert "KF-7" in capsys.readouterr().out
    assert ob.main(["--repo", str(tmp_path), "check-ledger", "--ledger", str(flag_ledger), "--watermark", str(wm)]) == 0
    monkeypatch.delenv(ob.SUBJECT_LEDGER_ENV)
    assert ob.main(["--repo", str(tmp_path), "check-ledger", "--watermark", str(wm)]) == 2  # default path absent


def test_check_ledger_watermark_env_override(tmp_path, monkeypatch):
    ledger, wm = _ledger(tmp_path), tmp_path / "from-env.json"
    monkeypatch.setenv(ob.WATERMARK_ENV, str(wm))
    ob.main(["--repo", str(tmp_path), "check-ledger", "--ledger", str(ledger), "--baseline"])
    assert wm.is_file()


# ---------- check-commits: the trailer check ----------

def _commit(src: Path, files: dict[str, str], message: str) -> str:
    for rel, content in files.items():
        path = src / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
        git(src, "add", rel)
    git(src, "commit", "-m", message)
    return git(src, "rev-parse", "HEAD")


def _range_repo(tmp_path):
    src = init_source(tmp_path)
    return src, git(src, "rev-parse", "HEAD")


@pytest.mark.parametrize("path", ["tools/coordination/x.ps1", "agents/x.md", ".claude/x.json", "CLAUDE.md"])
def test_a_finding_path_commit_without_a_trailer_fails(tmp_path, path):
    src, base = _range_repo(tmp_path)
    _commit(src, {path: "x\n"}, "touch a finding path")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    assert [p for ps in failures.values() for p in ps][0].startswith("MISSING_DOCTRINE_EXPORT")


def _quotepath_repo(tmp_path):
    """A scratch repo with git's DEFAULT path quoting pinned on, whatever the host's global config says."""
    src, base = _range_repo(tmp_path)
    git(src, "config", "core.quotepath", "true")
    return src, base


@pytest.mark.parametrize("path", ["agents/café.md", "tools/coordination/日本.ps1", ".claude/naïve.json"])
def test_a_non_ascii_finding_path_commit_without_a_trailer_fails(tmp_path, path):
    """git prints `agents/caf\\303\\251.md` quoted by default, which matches no prefix: bus de09cae."""
    src, base = _quotepath_repo(tmp_path)
    _commit(src, {path: "x\n"}, "touch a non-ASCII finding path")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    assert [p for ps in failures.values() for p in ps][0].startswith("MISSING_DOCTRINE_EXPORT")


def test_the_ascii_control_for_the_non_ascii_finding_path_fails_too(tmp_path):
    src, base = _quotepath_repo(tmp_path)
    _commit(src, {"agents/cafe.md": "x\n"}, "touch an ASCII finding path")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    assert [p for ps in failures.values() for p in ps][0].startswith("MISSING_DOCTRINE_EXPORT: touches agents/cafe.md")


def test_the_missing_trailer_message_names_the_real_non_ascii_path(tmp_path):
    src, base = _quotepath_repo(tmp_path)
    _commit(src, {"agents/café.md": "x\n"}, "touch a non-ASCII finding path")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    assert [p for ps in failures.values() for p in ps][0] == "MISSING_DOCTRINE_EXPORT: touches agents/café.md"


def test_a_non_ascii_outbox_item_name_is_refused_not_silently_skipped(tmp_path):
    """The quoted form began with a `"`, so the drain's prefix test dropped the item without a word."""
    src = init_source(tmp_path)
    git(src, "config", "core.quotepath", "true")
    _commit(src, {"doctrine-outbox/20260929-café-item.md": item_text()}, "add a non-ASCII item name")
    items = ob.load_outbox_items(src, "HEAD")
    assert [i["name"] for i in items] == ["20260929-café-item.md"]
    assert items[0]["error"].startswith("ITEM_BAD_FILENAME")


def test_a_non_ascii_outbox_item_added_in_range_is_seen_by_the_range_scan(tmp_path):
    src, base = _quotepath_repo(tmp_path)
    _commit(src, {"doctrine-outbox/20260929-café-item.md": item_text()}, "add a non-ASCII item name")
    assert ob.range_added_items(src, f"{base}..HEAD") == {"doctrine-outbox/20260929-café-item.md"}


def test_a_non_finding_path_commit_needs_no_trailer(tmp_path):
    src, base = _range_repo(tmp_path)
    _commit(src, {"src/foo.cpp": "x\n", "docs/y.md": "y\n"}, "ordinary product commit")
    assert ob.check_commits(src, f"{base}..HEAD", []) == {}


def test_none_with_a_real_reason_passes_and_a_short_one_fails(tmp_path):
    src, base = _range_repo(tmp_path)
    _commit(src, {"agents/a.md": "a\n"}, "ok\n\nDoctrine-Export: none tooling change with no fleet lesson")
    assert ob.check_commits(src, f"{base}..HEAD", []) == {}
    _commit(src, {"agents/b.md": "b\n"}, "bad\n\nDoctrine-Export: none n/a")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    assert len(failures) == 1
    assert "NEEDS_REASON_OF_4_WORDS" in next(iter(failures.values()))[0]


def test_outbox_trailer_needs_an_item_added_in_the_range_that_passes_validation(tmp_path):
    src, base = _range_repo(tmp_path)
    _commit(src, {"agents/a.md": "a\n", "doctrine-outbox/20260929-real-item.md": item_text()},
            "good\n\nDoctrine-Export: outbox 20260929-real-item.md")
    assert ob.check_commits(src, f"{base}..HEAD", []) == {}

    _commit(src, {"agents/b.md": "b\n"}, "cites nothing\n\nDoctrine-Export: outbox 20260929-not-there.md")
    _commit(src, {"agents/c.md": "c\n", "doctrine-outbox/20260929-leaky-item.md": item_text(body="### h\nmail x@example.com\n")},
            "leaky\n\nDoctrine-Export: outbox doctrine-outbox/20260929-leaky-item.md")
    _commit(src, {"agents/d.md": "d\n"}, "no item at all\n\nDoctrine-Export: outbox")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    reasons = sorted(p.split(":")[0] for ps in failures.values() for p in ps)
    assert reasons == ["DOCTRINE_EXPORT_OUTBOX_ITEM_INVALID", "DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE",
                       "DOCTRINE_EXPORT_OUTBOX_NEEDS_ITEM_FILE"]


EDIT_ITEM = "doctrine-outbox/20261202-edited-on-the-branch.md"
EDIT_TRAILER = "Doctrine-Export: outbox 20261202-edited-on-the-branch.md"


def _pushed_branch_repo(tmp_path, target_at_base: bool = True):
    """DOCTRINE-EXPORT-TRAILER-EDIT-OF-ADDED-ITEM-1: a PR branch off the target (`ob.DEFAULT_REF`) whose first commit
    ADDED an outbox item and was pushed (refs/remotes/fork/feature), so a lane's later range no longer holds the add."""
    src, base = _range_repo(tmp_path)
    if target_at_base:
        git(src, "update-ref", ob.DEFAULT_REF, base)
    git(src, "checkout", "-b", "feature")
    _commit(src, {"agents/a.md": "a\n", EDIT_ITEM: item_text()}, f"add the item\n\n{EDIT_TRAILER}")
    git(src, "update-ref", "refs/remotes/fork/feature", "HEAD")
    return src, base


def _reasons(failures: dict) -> list[str]:
    return sorted(p.split(":")[0] for ps in failures.values() for p in ps)


@pytest.mark.parametrize("rng", ["refs/remotes/fork/feature..HEAD", "BASE..HEAD"])
def test_an_outbox_trailer_on_an_edit_of_an_item_this_branch_added_passes(tmp_path, rng):
    """#835/#887/#895: the lane guard judged `refs/remotes/fork/<branch>..HEAD`, which no longer holds the commit that
    ADDED the item, so an edit under the same trailer read DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {"agents/b.md": "b\n", EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")},
            f"edit the item\n\n{EDIT_TRAILER}")
    assert ob.check_commits(src, rng.replace("BASE", base), []) == {}


def test_an_edit_of_an_item_this_branch_added_is_still_screened(tmp_path):
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### h\nmail x@example.com\n")}, f"leaky edit\n\n{EDIT_TRAILER}")
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == ["DOCTRINE_EXPORT_OUTBOX_ITEM_INVALID"]


@pytest.mark.parametrize("how", ["edit", "add"])
def test_an_item_is_screened_from_its_committed_bytes_never_a_replacement_blob(tmp_path, how):
    """Adversary A1 (adversary-e0564249.json): the admission read the history as committed, but the screen read the
    item through `git show`, which honours replace refs, so refs/replace/<leaky blob> -> <valid blob> screened the valid
    bytes and admitted a commit whose committed item leaks an address. The item text is read as committed too. `add` is
    the same read on the long-standing path (a range that holds the commit adding the item)."""
    src, base = _pushed_branch_repo(tmp_path)
    valid_blob = git(src, "rev-parse", f"HEAD:{EDIT_ITEM}")
    if how == "edit":
        rng = "refs/remotes/fork/feature..HEAD"
    else:
        git(src, "checkout", "-q", "-b", "fresh", base)
        rng = f"{base}..HEAD"
    leaky = item_text(body="### Example finding\nmail x@example.com\n")
    _commit(src, {EDIT_ITEM: leaky}, f"leaky {how}\n\n{EDIT_TRAILER}")
    assert _reasons(ob.check_commits(src, rng, [])) == ["DOCTRINE_EXPORT_OUTBOX_ITEM_INVALID"]
    git(src, "replace", git(src, "rev-parse", f"HEAD:{EDIT_ITEM}"), valid_blob)
    assert git(src, "show", f"HEAD:{EDIT_ITEM}") != leaky.strip()   # git itself now shows the valid bytes
    assert _reasons(ob.check_commits(src, rng, [])) == ["DOCTRINE_EXPORT_OUTBOX_ITEM_INVALID"]


@pytest.mark.parametrize("what", ["message", "tree"])
def test_a_commit_is_judged_by_its_committed_message_and_tree_never_a_replacement_commit(tmp_path, what):
    """Adversary A1 (adversary-b78eb760.json): check_commit read the message (`git show -s`) and the touched paths
    (`diff-tree`) with replace refs honoured, so refs/replace/<S> -> R, R carrying S's tree and parent plus an outbox
    trailer, supplied the trailer S never had, and the branch-item admission then accepted S. `tree`: R carries the
    parent's tree, so S's touch of agents/ disappears. Both are read from the committed commit object now."""
    src, base = _pushed_branch_repo(tmp_path)
    s = _commit(src, {"agents/b.md": "b\n", EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")},
                "edit the item\n")
    rng = "refs/remotes/fork/feature..HEAD"
    assert _reasons(ob.check_commits(src, rng, [])) == ["MISSING_DOCTRINE_EXPORT"]
    if what == "message":
        r = git(src, "commit-tree", f"{s}^{{tree}}", "-p", f"{s}^", "-m", f"edit the item\n\n{EDIT_TRAILER}")
    else:
        r = git(src, "commit-tree", f"{s}^^{{tree}}", "-p", f"{s}^", "-m", "edit the item\n")
    git(src, "replace", s, r)
    assert git(src, "show", "-s", "--format=%T %B", s) != git(src, "--no-replace-objects", "show", "-s", "--format=%T %B", s)
    assert _reasons(ob.check_commits(src, rng, [])) == ["MISSING_DOCTRINE_EXPORT"]


def test_an_edit_of_a_branch_item_is_refused_when_an_old_git_could_lazy_fetch_in_a_partial_clone(tmp_path, monkeypatch):
    """Adversary A2 (adversary-e0564249.json): the admission's reads set GIT_NO_LAZY_FETCH, which a git older than 2.44
    ignores, so in a promisor (partial) clone a target tree the repository lacks was fetched mid-check instead of the read
    failing. The admission now runs require_no_lazy_fetch_honoured first, as the bus reads do: an old git in a partial
    clone refuses; an old git in a full clone (nothing to fetch) and a new git judge as before."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5.windows.1\n")
    assert ob.check_commits(src, "refs/remotes/fork/feature..HEAD", []) == {}
    git(src, "config", "remote.origin.promisor", "true")
    # Adversary A1 (adversary-af88250e.json): the check's own reads now carry the old-git guard too, so the refusal comes
    # at the range walk, before the admission is reached: a failed read (GitError, exit 2 at the CLI), still never an admit.
    with pytest.raises(ob.GitError) as caught:
        ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])
    assert "GIT_TOO_OLD_FOR_NO_LAZY_FETCH" in str(caught.value)
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.56.0.windows.4\n")
    assert ob.check_commits(src, "refs/remotes/fork/feature..HEAD", []) == {}


@pytest.mark.parametrize("override", ["devnull", "empty", "false"])
def test_a_git_config_variable_does_not_hide_a_promisor_remote_from_the_old_git_guard(tmp_path, monkeypatch, override):
    """Adversary A1 (adversary-363371e7.json): GIT_CONFIG is read by `git config` ALONE (as if --file were given), so with it
    set to NUL, an empty file or a file saying promisor=false, the guard's config reads saw no promisor while every object
    read (show, log, diff-tree) still ran on the repository config, where the promisor remote is, and an old git could
    lazy-fetch. The guard's config reads drop GIT_CONFIG, so they see the configuration the object reads see."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    git(src, "config", "remote.origin.promisor", "true")
    if override == "devnull":
        monkeypatch.setenv("GIT_CONFIG", os.devnull)
    else:
        file = tmp_path / f"override-{override}.gitconfig"
        file.write_text("" if override == "empty" else "[remote \"origin\"]\n\tpromisor = false\n", encoding="utf-8")
        monkeypatch.setenv("GIT_CONFIG", str(file))
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5\n")
    with pytest.raises(ob.Unknown) as guard:
        ob.require_no_lazy_fetch_honoured(src)
    assert guard.value.code == "GIT_TOO_OLD_FOR_NO_LAZY_FETCH"
    with pytest.raises(ob.GitError, match="GIT_TOO_OLD_FOR_NO_LAZY_FETCH"):
        ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])
    assert ob.git_show_item_text(src, f"HEAD:{EDIT_ITEM}")[0] == 128
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.56.0\n")   # control: a git that honours the variable
    assert ob.check_commits(src, "refs/remotes/fork/feature..HEAD", []) == {}


@pytest.mark.parametrize("value", ["false", "off", "no", "0", "", "0x0", "0k", "0m", "0g", "0K"])
def test_an_old_git_in_a_full_clone_with_a_false_promisor_setting_still_admits_an_edit(tmp_path, monkeypatch, value):
    """Adversary A2 (adversary-16d9c475.json): the lazy-fetch guard read the PRESENCE of remote.<name>.promisor as a
    promisor clone, so `promisor = false` (or off, no, 0, empty) refused a valid edit on an old git. Git's boolean decides.
    Adversary A1 (adversary-cfcd9dc6.json): the hand parser read only decimal integers, so the git-false spellings 0x0, 0k,
    0m, 0g and 0K still refused; git itself now normalizes the boolean."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5.windows.1\n")
    git(src, "config", "remote.review.promisor", value)
    assert ob.check_commits(src, "refs/remotes/fork/feature..HEAD", []) == {}


@pytest.mark.parametrize("value", ["1k", "0x1", "true", "-1"])
def test_an_old_git_with_a_true_or_unreadable_promisor_setting_refuses_an_edit(tmp_path, monkeypatch, value):
    """Controls for adversary A1 (adversary-cfcd9dc6.json): a value git reads as true (1k, 0x1, -1) keeps the old-git
    refusal. A value git cannot read as a boolean (junk) never reaches the guard here: git's own log dies on it first, which
    already refuses; the guard's own answer for it (refuse, so unknown never passes) is in the differential row below."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5.windows.1\n")
    git(src, "config", "remote.review.promisor", value)
    with pytest.raises(ob.GitError) as caught:   # the check's own reads refuse first (adversary A1 of adversary-af88250e.json)
        ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])
    assert "GIT_TOO_OLD_FOR_NO_LAZY_FETCH" in str(caught.value)


def _promisor_spellings() -> list[str]:
    """Generated remote.<name>.promisor spellings: signs, radix prefixes, digits and unit suffixes git's integer reader takes,
    the boolean words in mixed case, and near-misses git refuses."""
    numbers = [f"{sign}{radix}{digits}" for sign in ("", "-", "+") for radix in ("", "0x", "0X", "0")
               for digits in ("0", "1", "00", "10", "ff")]
    suffixed = [f"{n}{unit}" for n in ("0", "1", "0x0", "07") for unit in ("k", "K", "m", "M", "g", "G", "t", "x")]
    words = ["false", "FALSE", "No", "oFF", "true", "TRUE", "Yes", "oN", "  0", "0 ", "1 ", "nope", "0.0", "0b0"]
    return sorted(set(numbers + suffixed + words))


def test_the_old_git_promisor_guard_agrees_with_git_on_generated_spellings(tmp_path, monkeypatch):
    """Differential test against an exact oracle, git itself (adversary A1 of adversary-cfcd9dc6.json was a hand parser that
    disagreed with git): for every generated spelling, the old-git guard refuses exactly when `git config --bool --get`
    does not print false (true, or a value git cannot read as a boolean)."""
    repo = tmp_path / "r"
    repo.mkdir()
    git(repo, "init", "-q")
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5.windows.1\n")
    disagreements = []
    for value in _promisor_spellings():
        git(repo, "config", "remote.review.promisor", value)
        oracle = subprocess.run(["git", "-C", str(repo), "config", "--bool", "--get", "remote.review.promisor"],
                                capture_output=True, text=True)
        git_says_promisor = not (oracle.returncode == 0 and oracle.stdout.strip() == "false")
        try:
            ob.require_no_lazy_fetch_honoured(repo)
            refused = False
        except ob.Unknown as e:
            assert e.code == "GIT_TOO_OLD_FOR_NO_LAZY_FETCH"
            refused = True
        if refused != git_says_promisor:
            disagreements.append((value, oracle.returncode, oracle.stdout.strip(), refused))
    assert not disagreements, disagreements


def _set_env_config(monkeypatch, *pairs: tuple[str, str]) -> None:
    monkeypatch.setenv("GIT_CONFIG_COUNT", str(len(pairs)))
    for n, (key, value) in enumerate(pairs):
        monkeypatch.setenv(f"GIT_CONFIG_KEY_{n}", key)
        monkeypatch.setenv(f"GIT_CONFIG_VALUE_{n}", value)


@pytest.mark.parametrize("value,admitted", [("false", True), ("true", False)])
def test_a_carriage_return_in_a_promisor_key_does_not_change_the_old_git_answer(tmp_path, monkeypatch, value, admitted):
    """Adversary A2 (adversary-ec5df448.json), its literal key: git output read in text mode turned the CR inside the remote
    name into the newline that ends a key, so the value read was `break.promisor\\nfalse` and a full clone was refused. The
    config output is read as bytes now. Control: the same key set to true on an old git still refuses."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5\n")
    assert ob.check_commits(src, "refs/remotes/fork/feature..HEAD", []) == {}   # control: a normal full clone
    _set_env_config(monkeypatch, ("remote.line\rbreak.promisor", value))
    if admitted:
        assert ob.check_commits(src, "refs/remotes/fork/feature..HEAD", []) == {}
    else:
        with pytest.raises(ob.GitError, match="GIT_TOO_OLD_FOR_NO_LAZY_FETCH"):
            ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])


def test_the_old_git_promisor_guard_agrees_with_git_on_generated_remote_names(tmp_path, monkeypatch):
    """Differential test against git itself for the KEY half (the spellings test above covers the value half): for every
    generated remote name git accepts, holding control characters, separators and key look-alikes, the guard refuses
    exactly when `git config --bool --get <key>` does not print false."""
    repo = tmp_path / "r"
    repo.mkdir()
    git(repo, "init", "-q")
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5\n")
    pieces = ["\r", "\r\r", " ", "\t", "\x0b", "\x0c", "\x1c", "\x1d", "\x7f", "\u0085", " ", "=", ".", "é", "日本",
              "\rfalse", "false\r", "\rtrue\r", ".promisor", "extensions.partialclone", "\rextensions.partialclone"]
    names = [f"{head}{piece}{tail}" for piece in pieces for head, tail in (("a", "b"), ("a", ""), ("", "b"))]
    disagreements = []
    for name in names:
        for value in ("false", "0x0", "true", "1k", "junk"):
            key = f"remote.{name}.promisor"
            _set_env_config(monkeypatch, (key, value))
            oracle = subprocess.run(["git", "-C", str(repo), "config", "--bool", "--get", key], capture_output=True)
            git_says_promisor = not (oracle.returncode == 0 and oracle.stdout.strip() == b"false")
            try:
                ob.require_no_lazy_fetch_honoured(repo)
                refused = False
            except ob.Unknown as e:
                assert e.code == "GIT_TOO_OLD_FOR_NO_LAZY_FETCH"
                refused = True
            if refused != git_says_promisor:
                disagreements.append((name, value, oracle.returncode, oracle.stdout, refused))
    assert not disagreements, disagreements


@pytest.mark.parametrize("name", ["plain.md", "a\rb.md", "a\r\nb.md", "end\r", "é\r.md"])
def test_a_path_list_keeps_a_carriage_return_in_a_path(tmp_path, name):
    """The sibling sites of the same adversary finding: a path git lists NUL-separated was read in text mode too, so a CR in
    it became a newline. Built with mktree (Windows cannot hold such a file), read by every path-list helper."""
    src, base = _range_repo(tmp_path)
    blob = subprocess.run(["git", "-C", str(src), "hash-object", "-w", "--stdin"], input=b"x\n", capture_output=True, check=True).stdout.strip()
    entry = b"100644 blob " + blob + b"\t" + name.encode("utf-8") + b"\0"
    tree = subprocess.run(["git", "-C", str(src), "mktree", "-z"], input=entry, capture_output=True, check=True).stdout.decode().strip()
    sha = git(src, "commit-tree", tree, "-m", "odd name")
    assert ob.git_paths(src, "ls-tree", "-r", "--name-only", sha) == [name]
    assert ob.git_paths_committed(src, "diff-tree", "--no-commit-id", "--name-only", "-r", "--root", sha) == [name]
    assert ob.path_at(src, sha, name) is True
    assert ob.path_at(src, base, name) is False


@pytest.mark.parametrize("values", [("true", "false"), ("true", "0x0"), ("false", "true")])
def test_an_overridden_true_promisor_setting_still_lazy_fetches_so_an_old_git_refuses(tmp_path, monkeypatch, values):
    """DISTINGUISH for adversary A1 of adversary-73733db2.json, which asked that `promisor = true` followed by `promisor =
    false` be read by its LAST value (as `git config --get` prints it). Git's lazy fetch does not: its promisor-remote list
    takes a remote on ANY true occurrence and a later false never drops it. Measured here (and in the r5 run dir,
    probe-multivalue-promisor.txt): such a repository FETCHES a missing object, so the old-git guard must keep refusing it."""
    src = tmp_path / "src"
    src.mkdir()
    git(src, "init", "-q")
    (src / "f.txt").write_text("probe blob\n", encoding="utf-8")
    git(src, "add", "f.txt")
    git(src, "commit", "-q", "-m", "x")
    oid = git(src, "rev-parse", "HEAD:f.txt")
    origin = tmp_path / "origin.git"
    subprocess.run(["git", "clone", "-q", "--bare", "--no-local", str(src), str(origin)], check=True, capture_output=True)
    git(origin, "config", "uploadpack.allowAnySHA1InWant", "true")
    repo = tmp_path / "local"
    repo.mkdir()
    git(repo, "init", "-q")
    git(repo, "remote", "add", "origin", origin.as_uri())
    for value in values:
        git(repo, "config", "--add", "remote.origin.promisor", value)
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5.windows.1\n")
    with pytest.raises(ob.Unknown) as caught:
        ob.require_no_lazy_fetch_honoured(repo)
    assert caught.value.code == "GIT_TOO_OLD_FOR_NO_LAZY_FETCH"
    env = {k: v for k, v in os.environ.items() if k != "GIT_NO_LAZY_FETCH"}
    subprocess.run(["git", "-C", str(repo), "cat-file", "-p", oid], capture_output=True, env=env, timeout=60)
    listed = subprocess.run(["git", "-C", str(repo), "cat-file", "--batch-all-objects", "--batch-check"], capture_output=True,
                            text=True, env={**os.environ, "GIT_NO_LAZY_FETCH": "1"}, timeout=60).stdout
    assert any(line.split(" ", 1)[0] == oid for line in listed.splitlines()), "git did not lazy-fetch: the guard's premise changed"


def test_an_old_git_in_a_partial_clone_refuses_an_item_read_when_the_range_holds_the_add(tmp_path, monkeypatch):
    """Adversary A2 (adversary-73733db2.json): when the range holds the commit that ADDS the item, check_commit skips
    edits_branch_item (and its old-git guard), and git_show_item_text read the blob with only GIT_NO_LAZY_FETCH, which a git
    older than 2.44 ignores, so a partial clone could fetch it. The guard now runs inside git_show_item_text, so every item
    read of the commit check (check_commit, check_commit_bare, _item_key) refuses on an old git in a partial clone. The drain's
    read (load_outbox_items) is not a commit check and reads as on master (opus r7 B3)."""
    src, base = _pushed_branch_repo(tmp_path)
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5.windows.1\n")
    assert ob.check_commits(src, f"{base}..HEAD", []) == {}
    git(src, "config", "remote.origin.promisor", "true")
    # The check's own reads (range walk, paths, message) carry the same old-git guard (adversary A1 of
    # adversary-af88250e.json), so the refusal now comes at the first of them, as a failed read, before any item read.
    with pytest.raises(ob.GitError) as refused:
        ob.check_commits(src, f"{base}..HEAD", [])
    assert "GIT_TOO_OLD_FOR_NO_LAZY_FETCH" in str(refused.value)
    assert [i["path"] for i in ob.load_outbox_items(src, "HEAD") if "error" not in i] == [EDIT_ITEM]
    # adversary A1 (adversary-3144d818.json): a refused read is a read failure, never "not an item" (None skipped the check).
    with pytest.raises(ob.GitError) as caught:
        ob._item_key(src, "HEAD", EDIT_ITEM)
    assert "GIT_TOO_OLD_FOR_NO_LAZY_FETCH" in str(caught.value)
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.56.0.windows.4\n")
    assert ob.check_commits(src, f"{base}..HEAD", []) == {}


def test_an_item_read_on_an_old_git_in_a_partial_clone_starts_no_show_process(tmp_path, monkeypatch):
    """Adversary A2 (adversary-73733db2.json), at the shared read: the refusal comes BEFORE any `git show`, so old git never
    gets the chance to fetch; the read reports the guard's code as its error."""
    src, base = _pushed_branch_repo(tmp_path)
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5.windows.1\n")
    git(src, "config", "remote.origin.promisor", "true")
    real = subprocess.run
    shows: list[list] = []

    def spy(cmd, *args, **kwargs):
        if isinstance(cmd, list) and "show" in cmd:
            shows.append(cmd)
        return real(cmd, *args, **kwargs)

    monkeypatch.setattr(ob.subprocess, "run", spy)
    rc, text, err, lone_cr = ob.git_show_item_text(src, f"HEAD:{EDIT_ITEM}")
    assert rc != 0 and text == "" and not lone_cr
    assert "GIT_TOO_OLD_FOR_NO_LAZY_FETCH" in err
    assert shows == []


def test_an_item_is_read_without_lazy_fetch(tmp_path, monkeypatch):
    """Adversary A1 (adversary-16d9c475.json): after the protected admission, the item blob was read by a `git show`
    without GIT_NO_LAZY_FETCH, so a promisor clone could fetch the blob instead of the read failing. Every item read
    (git_show_item_text) now carries it."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    real = subprocess.run
    seen: list[str | None] = []

    def spy(cmd, *args, **kwargs):
        if isinstance(cmd, list) and "show" in cmd and any(str(c).endswith(EDIT_ITEM) for c in cmd):
            seen.append((kwargs.get("env") or {}).get("GIT_NO_LAZY_FETCH"))
        return real(cmd, *args, **kwargs)

    monkeypatch.setattr(ob.subprocess, "run", spy)
    assert ob.check_commits(src, "refs/remotes/fork/feature..HEAD", []) == {}
    assert seen and all(v == "1" for v in seen), seen


@pytest.mark.parametrize("range_of", ["edit_only", "full"])
def test_every_git_read_of_the_commit_check_sets_no_lazy_fetch(tmp_path, monkeypatch, range_of):
    """Adversary A1 (adversary-af88250e.json): the commit check's own reads (range walk, added items, each commit's paths and
    message, the trailer read) went through git_committed / git_paths_committed, which set GIT_NO_REPLACE_OBJECTS but NOT
    GIT_NO_LAZY_FETCH, so a promisor clone could fetch A's tree before the admission's own guarded reads ran, and the admission
    then saw the fetched object. Every git process the check starts now carries GIT_NO_LAZY_FETCH=1 (the `--version` probe
    excepted: it reads no object)."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n"), "agents/b.md": "b\n"},
            f"edit the item\n\n{EDIT_TRAILER}")
    real = subprocess.run
    seen: list[tuple[str, str | None]] = []

    def spy(cmd, *args, **kwargs):
        if isinstance(cmd, list) and cmd and cmd[0] == "git" and "--version" not in cmd:
            seen.append((" ".join(str(c) for c in cmd[3:9]), (kwargs.get("env") or {}).get("GIT_NO_LAZY_FETCH")))
        return real(cmd, *args, **kwargs)

    monkeypatch.setattr(ob.subprocess, "run", spy)
    rev_range = "refs/remotes/fork/feature..HEAD" if range_of == "edit_only" else f"{base}..HEAD"
    assert ob.check_commits(src, rev_range, []) == {}
    assert seen, "the spy saw no git process"
    assert [call for call, lazy in seen if lazy != "1"] == []
    # With a sent ledger the check also keys the edited item, whose PENDING source commit is another git read (added_in).
    ledger = tmp_path / "sent.jsonl"
    ledger.write_text(json.dumps({"key": "0" * 16}) + "\n", encoding="utf-8")
    seen.clear()
    assert ob.check_commits(src, rev_range, [], ledger=ledger) == {}
    assert any(call.endswith("log --diff-filter=A") for call, _lazy in seen), seen
    assert [call for call, lazy in seen if lazy != "1"] == []


def test_the_hook_entries_of_the_commit_check_set_no_lazy_fetch(tmp_path, monkeypatch):
    """r8 (opus B3) took the setting out of the one launcher, so the reads the hook commands make BEFORE check_commit (the
    stop hook's range walk, the pre-push base lookup) name it themselves: the commit check still never fetches."""
    src, base = _pushed_branch_repo(tmp_path)
    git(src, "update-ref", "refs/remotes/fork/master", base)
    real = subprocess.run
    seen: list[tuple[list, str | None]] = []

    def spy(cmd, *args, **kwargs):
        if isinstance(cmd, list) and cmd and cmd[0] == "git" and "--version" not in cmd:
            seen.append((cmd, (kwargs.get("env") or {}).get("GIT_NO_LAZY_FETCH")))
        return real(cmd, *args, **kwargs)

    monkeypatch.setattr(ob.subprocess, "run", spy)
    monkeypatch.setattr(ob, "PRE_PUSH_REFS", ("refs/heads/master",))
    assert ob._remote_default_base(src, "fork", git(src, "rev-parse", "HEAD")) == base
    monkeypatch.setattr(sys, "stdin", io.StringIO("{}"))
    assert ob.cmd_stop(src, f"{base}..HEAD", []) == 0
    tool_calls = [(cmd, lazy) for cmd, lazy in seen if "core.safecrlf=false" in cmd and "user.name=t" not in cmd]
    assert tool_calls and [cmd for cmd, lazy in tool_calls if lazy != "1"] == []


def _blob_none_clone(tmp_path: Path, origin: Path, name: str) -> Path:
    """A partial clone that holds commits and trees and NO blob (nothing is checked out, so nothing was fetched)."""
    git(origin, "config", "uploadpack.allowFilter", "true")
    git(origin, "config", "uploadpack.allowAnySHA1InWant", "true")
    clone = tmp_path / name
    subprocess.run(["git", "clone", "-q", "--filter=blob:none", "--no-checkout", origin.as_uri(), str(clone)], check=True, capture_output=True)
    return clone


def _holds(repo: Path, oid: str) -> bool:
    """Whether the object store of `repo` holds `oid`, asked so that the question itself cannot fetch it."""
    listed = subprocess.run(["git", "-C", str(repo), "cat-file", "--batch-all-objects", "--batch-check"], capture_output=True, text=True,
                            env={**os.environ, "GIT_NO_LAZY_FETCH": "1"}, timeout=60, check=True).stdout
    return any(line.split(" ", 1)[0] == oid for line in listed.splitlines())


def test_a_partial_bus_clone_answers_from_the_published_content_never_absent(tmp_path):
    """opus r7 B3: r7 set GIT_NO_LAZY_FETCH on EVERY git call, and bus_file_at reads a failed `git show` as "no such file",
    so on a blob:none bus clone a published item read as "TRAPS.md does not exist". The bus reads fetch, as on master."""
    bare, hand_sha = _bus_with_hand_entry(tmp_path)
    clone = _blob_none_clone(tmp_path, bare, "bus-partial")
    tip = git(clone, "rev-parse", "origin/master")
    blob = git(clone, "rev-parse", f"{hand_sha}:TRAPS.md")
    assert not _holds(clone, blob), "the fixture is not a partial clone"
    item = ob.parse_item(item_text(published_as=hand_sha[:12], body="### Hand written finding\nwritten by hand, no marker\n"))
    assert ob.verify_published_as(clone, tip, item) is None
    assert "### Hand written finding" in ob.bus_file_at(clone, tip, "TRAPS.md")
    assert ob.key_on_bus(clone, tip, "TRAPS.md", "0" * 16) is False


def test_a_drain_through_a_partial_bus_clone_publishes_as_on_master(tmp_path):
    """opus r7 B3, the write half: `git worktree add` checks out blobs a partial clone lacks, and the drain finds the
    marker of an item already on the bus. Neither may fail or answer "absent" for want of a fetch."""
    bare, _seed = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20261203-through-a-partial-clone.md", body="### Through a partial clone\nbody\n")
    report = ob.drain(src, _blob_none_clone(tmp_path, bare, "bus-partial"), "HEAD", tmp_path / "sent-1.jsonl", [], push=True)
    assert report["pushed"] is True and len(report["published"]) == 1 and report["refused"] == []
    again = ob.drain(src, _blob_none_clone(tmp_path, bare, "bus-partial-2"), "HEAD", tmp_path / "sent-2.jsonl", [], push=True)
    assert again["published"] == [] and len(again["already_sent"]) == 1


@pytest.mark.parametrize("range_of", ["edit_only", "full"])
def test_the_commit_check_never_fetches_in_a_partial_clone_and_the_drain_read_does(tmp_path, range_of):
    """Control for the same change, by behaviour and not only by environment: in a blob:none clone of the project the check
    refuses on the item blob it lacks and leaves it missing; the drain's item read (not a commit check) reads it, as on master."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n"), "agents/b.md": "b\n"},
            f"edit the item\n\n{EDIT_TRAILER}")
    origin = tmp_path / "project.git"
    subprocess.run(["git", "clone", "-q", "--bare", "--no-local", str(src), str(origin)], check=True, capture_output=True)
    pushed = git(src, "rev-parse", "refs/remotes/fork/feature")
    clone = _blob_none_clone(tmp_path, origin, "project-partial")
    git(clone, "update-ref", ob.DEFAULT_REF, base)
    blob = git(clone, "rev-parse", f"HEAD:{EDIT_ITEM}")
    assert not _holds(clone, blob), "the fixture is not a partial clone"
    try:
        refused = ob.check_commits(clone, f"{pushed if range_of == 'edit_only' else base}..HEAD", []) != {}
    except ob.GitError:
        refused = True
    assert refused and not _holds(clone, blob)
    assert [i["path"] for i in ob.load_outbox_items(clone, "HEAD") if "error" not in i] == [EDIT_ITEM]
    assert _holds(clone, blob)


def test_the_commit_check_reads_refuse_on_an_old_git_in_a_partial_clone(tmp_path, monkeypatch):
    """Adversary A1 (adversary-af88250e.json), the old-git half: a git older than 2.44 ignores GIT_NO_LAZY_FETCH, so the
    commit check's own reads carry the same old-git guard as the item read; they refuse (GitError naming the code) before any
    git process starts, never answering from a lazily fetched object."""
    src, base = _pushed_branch_repo(tmp_path)
    monkeypatch.setattr(ob, "git_version_text", lambda: "git version 2.43.5.windows.1\n")
    git(src, "config", "remote.origin.promisor", "true")
    real = subprocess.run
    started: list[list] = []

    def spy(cmd, *args, **kwargs):
        if isinstance(cmd, list) and cmd and cmd[0] == "git":
            started.append(cmd)
        return real(cmd, *args, **kwargs)

    monkeypatch.setattr(ob.subprocess, "run", spy)
    for call in (lambda: ob.git_paths_committed(src, "diff-tree", "--no-commit-id", "--name-only", "-r", "HEAD"),
                 lambda: ob.git_committed(src, "show", "-s", "--format=%B", "HEAD")):
        with pytest.raises(ob.GitError) as caught:
            call()
        assert "GIT_TOO_OLD_FOR_NO_LAZY_FETCH" in str(caught.value)
    assert [c for c in started if "config" not in c] == []


def test_an_outbox_trailer_on_a_commit_that_does_not_touch_the_branch_item_is_still_refused(tmp_path):
    """In the EDIT-ONLY range (it starts at the pushed branch). A full range holding the add admits it: see
    test_a_full_range_that_holds_the_add_admits_an_untouched_citation."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {"agents/b.md": "b\n"}, f"does not touch the item\n\n{EDIT_TRAILER}")
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == [
        "DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]


def test_a_full_range_that_holds_the_add_admits_an_untouched_citation(tmp_path):
    """Sol r1 B1: the refusal above is scoped to the edit-only range. A range that also holds the commit ADDING the item
    judges a citation by range membership (pre-existing; this card does not change it), so the handoff card says so. If a
    later card closes this, this test and the card's scope sentence change together."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {"agents/b.md": "b\n"}, f"does not touch the item\n\n{EDIT_TRAILER}")
    assert ob.check_commits(src, f"{base}..HEAD", []) == {}
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == [
        "DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]


def test_an_outbox_trailer_naming_an_item_absent_from_the_branch_is_still_refused(tmp_path):
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {"agents/b.md": "b\n"}, "cites nothing\n\nDoctrine-Export: outbox 20261202-not-on-the-branch.md")
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == [
        "DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]


def test_an_outbox_trailer_on_an_edit_of_an_item_already_on_the_target_is_still_refused(tmp_path):
    """Editing published doctrine is not an edit of the PR's own item: the item is present at the merge-base."""
    src, base = _range_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text()}, f"landed earlier\n\n{EDIT_TRAILER}")
    git(src, "update-ref", ob.DEFAULT_REF, "HEAD")
    landed = git(src, "rev-parse", "HEAD")
    git(src, "checkout", "-b", "feature")
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit published\n\n{EDIT_TRAILER}")
    assert _reasons(ob.check_commits(src, f"{landed}..HEAD", [])) == ["DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]


def test_an_outbox_trailer_on_an_edit_of_an_item_the_target_also_holds_is_still_refused(tmp_path):
    """The branch added the item, but the target (moved on since the branch left it) holds the same path too."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    git(src, "checkout", "-b", "target-side", base)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nLanded elsewhere.\n")}, f"landed on the target\n\n{EDIT_TRAILER}")
    git(src, "update-ref", ob.DEFAULT_REF, "HEAD")
    git(src, "checkout", "feature")
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == [
        "DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]


def test_an_edit_of_a_branch_item_judges_one_target_commit_even_when_the_target_moves_mid_check(tmp_path, monkeypatch):
    """Adversary A1 (adversary-b76eaa00.json): the exception resolved `default_ref` three times (tip check, merge-base,
    path read), so a target that advanced between the reads mixed two commits' answers. T1 holds the item (refuse); T2,
    a child of a merge that kept it and then deleted it, does not. The ref moves T1 -> T2 right after the merge-base
    call. A single resolved commit id reads T1 throughout and refuses; a re-read of the ref reads T2 and admits."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    git(src, "checkout", "-b", "target-side", base)
    _commit(src, {EDIT_ITEM: item_text()}, f"landed on the target\n\n{EDIT_TRAILER}")
    git(src, "update-ref", ob.DEFAULT_REF, "HEAD")
    git(src, "checkout", "-b", "merged")
    git(src, "merge", "--no-edit", "refs/remotes/fork/feature")
    git(src, "rm", "-q", EDIT_ITEM)
    git(src, "commit", "-m", "the target later deletes the item")
    later = git(src, "rev-parse", "HEAD")
    git(src, "checkout", "feature")
    real = ob._run_git   # every git read goes through it (git_try, path_at, git_as_committed), so the ref moves whichever one reads
    moved: list[str] = []

    def moving_run_git(repo, args, *rest, **kwargs):
        result = real(repo, args, *rest, **kwargs)
        if "merge-base" in args and not moved:
            git(src, "update-ref", ob.DEFAULT_REF, later)
            moved.append(later)
        return result

    monkeypatch.setattr(ob, "_run_git", moving_run_git)
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == [
        "DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]
    assert moved, "no merge-base read ran, so the target never moved mid-check"


def test_an_edit_of_a_branch_item_is_refused_when_any_best_merge_base_holds_it(tmp_path):
    """Adversary A1 (adversary-85858218.json), a criss-cross history: A adds the item, B (newer) does not, the target T
    merges both and deletes the item, the pushed branch P merges both and keeps it, and S edits it. A and B are BOTH
    best merge-bases of T and S; plain `merge-base` names only B, where the item is absent, and admitted an edit of an
    item the target once held. Every best base must lack it."""
    src, base = _range_repo(tmp_path)

    def commit_on(branch: str, parent: str, files: dict[str, str], age: int) -> str:
        git(src, "checkout", "-q", "-b", branch, parent)
        for rel, content in files.items():
            (src / rel).parent.mkdir(parents=True, exist_ok=True)
            (src / rel).write_text(content, encoding="utf-8")
            git(src, "add", rel)
        git(src, "commit", "-m", branch, env=dated(age))
        return git(src, "rev-parse", "HEAD")

    a = commit_on("a", base, {EDIT_ITEM: item_text(), "agents/a.md": "a\n"}, 300)
    commit_on("b", base, {"agents/b.md": "b\n"}, 100)
    git(src, "checkout", "-q", "-b", "t", "b")
    git(src, "merge", "--no-commit", "--no-ff", "a")
    git(src, "rm", "-q", "-f", EDIT_ITEM)
    git(src, "commit", "-m", "t: merges a and b, deletes the item", env=dated(60))
    git(src, "update-ref", ob.DEFAULT_REF, "HEAD")
    git(src, "checkout", "-q", "-b", "p", a)
    git(src, "merge", "--no-commit", "--no-ff", "b")
    git(src, "commit", "-m", "p: merges b and a, keeps the item", env=dated(50))
    git(src, "update-ref", "refs/remotes/fork/feature", "HEAD")
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    assert len(git(src, "merge-base", "--all", ob.DEFAULT_REF, "HEAD").split()) == 2
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == [
        "DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]


@pytest.mark.parametrize("hide", ["shallow", "replace", "grafts", "env-replace-base", "env-graft-file", "env-shallow-file"])
def test_an_edit_of_a_branch_item_is_refused_when_the_history_is_truncated_or_rewritten(tmp_path, monkeypatch, hide):
    """Adversary A1 (adversary-c8bc4279.json): O lacks the item, A adds it, C (parent A) deletes it, B (parent O) is
    unrelated, the target T merges C and B, the pushed branch is A, and S (parent A) edits the item. With the whole history
    A is the best merge-base of T and S and holds the item. A shallow boundary at C, a replace ref or a graft that gives C no
    parent hides A, so merge-base answers O (item absent) and the edit was admitted. A history git does not read in
    full proves nothing: the refusal stands. The control asserts the full history refuses first."""
    src, base = _range_repo(tmp_path)

    def commit_on(branch: str, parent: str, files: dict[str, str], age: int) -> str:
        git(src, "checkout", "-q", "-b", branch, parent)
        for rel, content in files.items():
            (src / rel).parent.mkdir(parents=True, exist_ok=True)
            (src / rel).write_text(content, encoding="utf-8")
            git(src, "add", rel)
        git(src, "commit", "-m", branch, env=dated(age))
        return git(src, "rev-parse", "HEAD")

    a = commit_on("a", base, {EDIT_ITEM: item_text()}, 300)
    git(src, "checkout", "-q", "-b", "c", a)
    git(src, "rm", "-q", "-f", EDIT_ITEM)
    git(src, "commit", "-m", "c: deletes the item", env=dated(200))
    c = git(src, "rev-parse", "HEAD")
    commit_on("b", base, {"docs/side.md": "side\n"}, 100)
    git(src, "checkout", "-q", "-b", "t", "b")
    git(src, "merge", "--no-commit", "--no-ff", "c")
    git(src, "commit", "-m", "t: merges c and b", env=dated(60))
    git(src, "update-ref", ob.DEFAULT_REF, "HEAD")
    git(src, "update-ref", "refs/remotes/fork/feature", a)
    git(src, "checkout", "-q", "-b", "s", a)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    refusal = ["DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]
    assert git(src, "merge-base", "--all", ob.DEFAULT_REF, "HEAD").split() == [a]
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == refusal
    if hide == "shallow":
        (src / ".git" / "shallow").write_text(c + "\n", encoding="utf-8")
    elif hide == "replace":
        git(src, "replace", "--graft", c)
    elif hide == "grafts":
        (src / ".git" / "info").mkdir(exist_ok=True)
        (src / ".git" / "info" / "grafts").write_text(c + "\n", encoding="utf-8")
    elif hide == "env-replace-base":      # adversary-47c1616d.json: the replace namespace moved off refs/replace/
        monkeypatch.setenv("GIT_REPLACE_REF_BASE", "refs/adversary-replacements/")
        git(src, "replace", "--graft", c)
    elif hide == "env-graft-file":
        (tmp_path / "grafts-elsewhere").write_text(c + "\n", encoding="utf-8")
        monkeypatch.setenv("GIT_GRAFT_FILE", str(tmp_path / "grafts-elsewhere"))
    else:
        (tmp_path / "shallow-elsewhere").write_text(c + "\n", encoding="utf-8")
        monkeypatch.setenv("GIT_SHALLOW_FILE", str(tmp_path / "shallow-elsewhere"))
    assert git(src, "merge-base", "--all", ob.DEFAULT_REF, "HEAD").split() == [base]
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == refusal


def _rewritable_history_repo(tmp_path: Path) -> tuple[Path, str, str, str]:
    """The graph of the truncated-or-rewritten test above, as (src, O, A, C): O lacks the item, A (parent O) adds it, C
    (parent A) deletes it, B (parent O) is unrelated, the target T merges C and B, the pushed branch is A, and HEAD S
    (parent A) edits the item. With the history as committed, A is the only best merge-base of T and S and holds the item."""
    src, base = _range_repo(tmp_path)
    git(src, "checkout", "-q", "-b", "a", base)
    (src / EDIT_ITEM).parent.mkdir(parents=True, exist_ok=True)
    (src / EDIT_ITEM).write_text(item_text(), encoding="utf-8")
    git(src, "add", EDIT_ITEM)
    git(src, "commit", "-m", "a: adds the item", env=dated(300))
    a = git(src, "rev-parse", "HEAD")
    git(src, "rm", "-q", "-f", EDIT_ITEM)
    git(src, "commit", "-m", "c: deletes the item", env=dated(200))
    c = git(src, "rev-parse", "HEAD")
    git(src, "checkout", "-q", "-b", "b", base)
    (src / "docs").mkdir(exist_ok=True)
    (src / "docs" / "side.md").write_text("side\n", encoding="utf-8")
    git(src, "add", "docs/side.md")
    git(src, "commit", "-m", "b", env=dated(100))
    git(src, "merge", "--no-commit", "--no-ff", c)
    git(src, "commit", "-m", "t: merges c and b", env=dated(60))
    git(src, "update-ref", ob.DEFAULT_REF, "HEAD")
    git(src, "update-ref", "refs/remotes/fork/feature", a)
    git(src, "checkout", "-q", "-b", "s", a)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    assert git(src, "merge-base", "--all", ob.DEFAULT_REF, "HEAD").split() == [a]
    return src, base, a, c


def test_an_edit_of_a_branch_item_is_refused_when_an_empty_replace_ref_base_reads_replacements_from_any_ref(tmp_path, monkeypatch):
    """Adversary A1 (adversary-d5579425.json): an explicitly EMPTY GIT_REPLACE_REF_BASE was skipped as unset, while git
    reads every ref as a replacement (named by its last path component), so refs/adversary/<C> -> R (C's tree, no parent)
    hid A, merge-base answered O and the edit was admitted. The ancestry reads ignore replacements altogether now."""
    src, base, a, c = _rewritable_history_repo(tmp_path)
    refusal = ["DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == refusal
    root = git(src, "commit-tree", f"{c}^{{tree}}", "-m", "r: c's tree with no parent")
    git(src, "update-ref", f"refs/adversary/{c}", root)
    assert git(src, "for-each-ref", "refs/replace/") == ""
    monkeypatch.setenv("GIT_REPLACE_REF_BASE", "")
    # git honours the empty base. The env is passed explicitly: on Windows an empty os.environ value may not reach the
    # inherited block, while ob builds its env dict from os.environ, which holds it.
    assert git(src, "merge-base", "--all", ob.DEFAULT_REF, "HEAD", env={"GIT_REPLACE_REF_BASE": ""}).split() == [base]
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == refusal


@pytest.mark.parametrize("before", ["merge-base", "ls-tree"])
@pytest.mark.parametrize("rewrite", ["replace", "grafts", "shallow"])
def test_an_edit_of_a_branch_item_is_refused_when_history_is_rewritten_while_the_check_runs(tmp_path, monkeypatch, rewrite, before):
    """Adversary A2 (adversary-d5579425.json): the completeness probes and the ancestry reads were separate git processes,
    so a writer that rewrote the history after the probes (a replace ref, a graft file, a shallow file) got an admission.
    The rewrite here lands right before the first `merge-base` or the first `ls-tree` git runs. Before the merge-base, a
    boundary at C hides A and the base reads O; before the tree read, `replace A C` gives A C's item-less tree. Each
    ancestry read now reads the history as committed in its own process, so nothing written meanwhile changes the answer."""
    src, base, a, c = _rewritable_history_repo(tmp_path)
    refusal = ["DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == refusal

    def install() -> None:   # a graft or shallow boundary cannot change A's own tree, so before ls-tree those two are controls
        if before == "ls-tree" and rewrite == "replace":
            git(src, "replace", a, c)
        elif rewrite == "replace":
            git(src, "replace", "--graft", c)
        elif rewrite == "grafts":
            (src / ".git" / "info").mkdir(exist_ok=True)
            (src / ".git" / "info" / "grafts").write_text(c + "\n", encoding="utf-8")
        else:
            (src / ".git" / "shallow").write_text(c + "\n", encoding="utf-8")

    real = ob._run_git
    fired: list[list[str]] = []

    def racing_run_git(repo, args, *rest, **kwargs):
        if not fired and before in args:
            fired.append(list(args))
            install()
        return real(repo, args, *rest, **kwargs)

    monkeypatch.setattr(ob, "_run_git", racing_run_git)
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == refusal
    assert fired, f"no `{before}` git call ran, so the rewrite never landed mid-check"


def _make_tree_unreadable(repo: Path, rev: str, subdir: str) -> None:
    """Remove the loose object of `rev:subdir`, so a read of any path under it fails (git exits 128)."""
    tree = git(repo, "rev-parse", f"{rev}:{subdir}")
    loose = repo / ".git" / "objects" / tree[:2] / tree[2:]
    os.chmod(loose, 0o644)  # git writes loose objects read-only; Windows refuses to unlink those
    loose.unlink()


def test_an_edit_of_a_branch_item_is_refused_when_the_target_tree_cannot_be_read(tmp_path):
    """Adversary A1 (adversary-5f4a0901.json): `cat-file -e` exits non-zero for an unreadable tree too, which read as
    "absent from the target" and admitted the edit. A failed read proves nothing, so the refusal stands."""
    src, base = _pushed_branch_repo(tmp_path)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    git(src, "checkout", "-b", "target-side", base)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nLanded elsewhere.\n")}, f"landed on the target\n\n{EDIT_TRAILER}")
    git(src, "update-ref", ob.DEFAULT_REF, "HEAD")
    git(src, "checkout", "feature")
    _make_tree_unreadable(src, ob.DEFAULT_REF, "doctrine-outbox")
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == [
        "DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]


def test_card_validator_on_bus_is_unknown_when_the_tip_tree_cannot_be_read(tmp_path):
    """Adversary A2, the sibling: an unreadable tip read as "no validator", so r14_gate skipped the R14.1 refusal."""
    src, base = _range_repo(tmp_path)
    _commit(src, {ob.CARD_VALIDATOR_REL: "// validator\n"}, "the bus carries the validator")
    assert ob.card_validator_on_bus(src, "HEAD") is True
    _make_tree_unreadable(src, "HEAD", ob.CARD_VALIDATOR_REL.rsplit("/", 1)[0])
    with pytest.raises(ob.Unknown, match="BUS_TIP_UNREADABLE"):
        ob.card_validator_on_bus(src, "HEAD")
    assert ob.card_validator_on_bus(src, base) is False


def test_an_edit_of_a_branch_item_is_refused_when_the_target_cannot_be_resolved(tmp_path):
    """No target ref, no merge-base to prove the item is the branch's own: today's refusal stands."""
    src, base = _pushed_branch_repo(tmp_path, target_at_base=False)
    _commit(src, {EDIT_ITEM: item_text(body="### Example finding\nEdited body text.\n")}, f"edit the item\n\n{EDIT_TRAILER}")
    assert _reasons(ob.check_commits(src, "refs/remotes/fork/feature..HEAD", [])) == [
        "DOCTRINE_EXPORT_OUTBOX_ITEM_NOT_ADDED_IN_RANGE"]


def test_a_garbled_trailer_fails_even_on_a_non_finding_path(tmp_path):
    src, base = _range_repo(tmp_path)
    _commit(src, {"src/a.cpp": "a\n"}, "garbled\n\nDoctrine-Export: maybe later")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    assert next(iter(failures.values()))[0].startswith("BAD_DOCTRINE_EXPORT")


def test_merge_commits_are_not_checked_but_their_branch_commits_are(tmp_path):
    src, base = _range_repo(tmp_path)
    git(src, "checkout", "-b", "feature")
    _commit(src, {"agents/a.md": "a\n"}, "branch commit\n\nDoctrine-Export: none tooling change with no fleet lesson")
    git(src, "checkout", "master")
    _commit(src, {"src/m.cpp": "m\n"}, "master moves on")
    git(src, "merge", "--no-ff", "feature", "-m", "Merge pull request #2 from feature")
    assert ob.check_commits(src, f"{base}..HEAD", []) == {}


def test_an_unresolvable_range_is_unknown_not_a_pass(tmp_path, capsys):
    src = init_source(tmp_path)
    assert ob.main(["--repo", str(src), "check-commits"]) == 2  # default refs/remotes/fork/master absent
    assert "RANGE_UNRESOLVED" in capsys.readouterr().err


def test_check_commits_cli_reports_failures_on_stderr(tmp_path, capsys):
    src, base = _range_repo(tmp_path)
    _commit(src, {"CLAUDE.md": "x\n"}, "touch")
    assert ob.main(["--repo", str(src), "check-commits", "--range", f"{base}..HEAD"]) == 1
    assert "MISSING_DOCTRINE_EXPORT" in capsys.readouterr().err


@pytest.mark.skipif(os.environ.get("GITHUB_EVENT_NAME") != "pull_request",
                    reason="runs only on a hosted pull_request event, where the PR's commit range is known")
def test_pull_request_commits_declare_doctrine_export():
    """The CI seam for the trailer check: every non-merge commit of THIS pull request that touches a
    finding path (tools/coordination/**, agents/**, .claude/**, CLAUDE.md) carries a valid
    `Doctrine-Export:` trailer. An unresolvable range raises, which fails the test."""
    event = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text(encoding="utf-8"))
    base, head = event["pull_request"]["base"]["sha"], event["pull_request"]["head"]["sha"]
    failures = ob.check_commits(REPO_ROOT, f"{base}..{head}", [])
    assert failures == {}, "\n".join(f"{sha[:12]}: {'; '.join(p)}" for sha, p in failures.items())


# ---------- validate CLI ----------

def test_validate_cli_ok_and_refused(tmp_path, capsys):
    good = tmp_path / "20260929-good-item.md"
    good.write_text(item_text(body="### heading\nbody\n"), encoding="utf-8")
    bad = tmp_path / "20260929-bad-item.md"
    bad.write_text("not front matter\n", encoding="utf-8")
    assert ob.main(["--repo", str(tmp_path), "validate", str(good)]) == 0
    assert ob.main(["--repo", str(tmp_path), "validate", str(bad)]) == 1
    assert "ITEM_NO_FRONT_MATTER" in capsys.readouterr().err


def test_validate_refuses_a_filename_the_drain_would_refuse_forever(tmp_path, capsys):
    """A slug over the limit passed validate but was refused by every drain as ITEM_BAD_FILENAME;
    found by the shipped-items test against the staged backfill (five of them were over)."""
    too_long = tmp_path / ("20260929-" + "a" * 62 + ".md")
    too_long.write_text(item_text(body="### heading\nbody\n"), encoding="utf-8")
    assert ob.main(["--repo", str(tmp_path), "validate", str(too_long)]) == 1
    assert "ITEM_BAD_FILENAME" in capsys.readouterr().err
    src = init_source(tmp_path, "namesrc")
    item_dir = src / "doctrine-outbox"
    item_dir.mkdir()
    (item_dir / too_long.name).write_text(item_text(body="### heading\nbody\n"), encoding="utf-8")
    git(src, "add", "doctrine-outbox")
    git(src, "commit", "-m", "long name")
    assert [i["error"].split(":")[0] for i in ob.load_outbox_items(src, "HEAD")] == ["ITEM_BAD_FILENAME"]


def test_validate_refuses_short_identity_via_cli(monkeypatch, tmp_path, capsys):
    monkeypatch.setattr(ob.socket, "gethostname", lambda: "ab")
    monkeypatch.delenv("COMPUTERNAME", raising=False)
    monkeypatch.setenv("USERNAME", "ab")
    monkeypatch.delenv("USER", raising=False)
    monkeypatch.delenv("USERPROFILE", raising=False)
    monkeypatch.delenv("HOME", raising=False)
    good = tmp_path / "20260929-good-item.md"
    good.write_text(item_text(body="### heading\nbody\n"), encoding="utf-8")
    assert ob.main(["--repo", str(tmp_path), "validate", str(good)]) == 1
    err = capsys.readouterr().err
    assert "SHORT_IDENTITY_UNSCREENABLE" in err and "ab" not in err


# ---------- the sent ledger and watermark never travel ----------

def test_gitignore_excludes_the_outbox_state_files_portably(tmp_path):
    """Present in the TRACKED .gitignore, not only a local exclude: proved in a brand new repo
    holding only that file."""
    clean = tmp_path / "gitignore-check-repo"
    clean.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "master", str(clean)], check=True, capture_output=True, text=True)
    (clean / ".gitignore").write_bytes((REPO_ROOT / ".gitignore").read_bytes())
    for rel in (ob.LEDGER_REL, ob.WATERMARK_REL, ob.DENY_FILE_REL):
        result = subprocess.run(["git", "-C", str(clean), "check-ignore", "-q", str(rel).replace("\\", "/")],
                                capture_output=True, text=True)
        assert result.returncode == 0, f"tracked .gitignore does not exclude {rel}"


def test_shipped_backfill_items_all_validate_and_screen_clean():
    """Every item committed under doctrine-outbox/ in this checkout parses and passes the Law-4
    screen, so the first drain cannot refuse one."""
    items = sorted(p for p in (REPO_ROOT / "doctrine-outbox").glob("*.md") if p.name != "README.md")
    for path in items:
        assert ob.ITEM_NAME_RE.match(path.name), path.name
        parsed = ob.parse_item(path.read_text(encoding="utf-8"))
        ob.screen_law4(parsed["body"], [])
        ob.screen_law4(path.name, [])
        assert path.read_text(encoding="utf-8").startswith("---\n") and "published_as" not in parsed["meta"]


# ---------- drain: acknowledgement and verification races (sol pre-review B1, B2) ----------
#
# Named mutations for this block (each turns the named test red, then is reverted):
#   M4  ignore that our own commit is on the refetched tip  -> test_lost_push_ack_that_landed_is_reported_published
#   M5  restore ls-remote equality (`remote_sha != head`)   -> test_ls_remote_descendant_of_the_pushed_commit_is_a_success

def _competitor_push(bare: Path, tmp_path: Path, tag: str) -> str:
    """Land one unrelated commit on the bus origin from a second clone; return its sha."""
    clone = tmp_path / f"competitor-{tag}"
    subprocess.run(["git", "clone", str(bare), str(clone)], check=True, capture_output=True, text=True)
    current = (clone / "TRAPS.md").read_bytes()
    addition = f"### Competitor {tag}\nbody\n<!-- outbox:{tag * 16} other:0123456789ab -->\n"
    (clone / "TRAPS.md").write_bytes(current + addition.encode("utf-8"))
    git(clone, "add", "TRAPS.md")
    git(clone, "commit", "-m", f"competing entry {tag}")
    git(clone, "push", "origin", "HEAD:refs/heads/master")
    return git(clone, "rev-parse", "HEAD")


def _ledger_rows(ledger: Path) -> list[dict]:
    if not ledger.exists():
        return []
    return [json.loads(line) for line in ledger.read_text(encoding="utf-8").splitlines() if line.strip()]


def test_lost_push_ack_that_landed_is_reported_published(tmp_path, monkeypatch):
    """B1. The bus accepted the push but the acknowledgement came back as a failure. The retry
    refetches, finds the key on the tip, and our own commit is an ancestor of that tip: that is
    a landed publication, not `pushed:false, published:[]`."""
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"
    real_git_try, calls = ob.git_try, {"pushes": 0}

    def lossy_git_try(repo, *args, **kw):
        if args and args[0] == "push":
            calls["pushes"] += 1
            rc, out, err = real_git_try(repo, *args, **kw)
            assert rc == 0, err
            if calls["pushes"] == 1:
                return 1, "", "simulated lost acknowledgement"
            return rc, out, err
        return real_git_try(repo, *args, **kw)

    monkeypatch.setattr(ob, "git_try", lossy_git_try)
    report = ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert calls["pushes"] == 1, "the retry must find the landed key, not push again"
    assert report["pushed"] is True
    assert len(report["published"]) == 1
    assert report["already_sent"] == []
    rows = _ledger_rows(ledger)
    assert [r["key"] for r in rows] == [report["published"][0]["key"]]
    assert rows[0]["bus_commit"] == report["published"][0]["bus_commit"]
    assert git_raw(clone, "show", "origin/master:TRAPS.md").count(b"outbox:") == 1


def test_a_key_landed_by_another_publisher_is_already_sent_not_published(tmp_path, monkeypatch):
    """The other half of B1: the push really was rejected and a different publisher landed the
    exact same block. Our commit is NOT on the tip, so it is already_sent, never `published`."""
    bare, clone = init_bus(tmp_path)
    rival_clone = tmp_path / "rival-bus-clone"
    subprocess.run(["git", "clone", str(bare), str(rival_clone)], check=True, capture_output=True, text=True)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    real_git_try, state = ob.git_try, {"armed": True}

    def rejecting_git_try(repo, *args, **kw):
        if args and args[0] == "push" and state["armed"]:
            state["armed"] = False
            # The rival builds the same block on the same tip with the same pinned identity, so
            # within one clock second its commit would be byte-identical to ours -- and an
            # identical commit IS ours. Date it differently so it is a different publisher's.
            with monkeypatch.context() as m:
                m.setenv("GIT_AUTHOR_DATE", "2001-01-01T00:00:00Z")
                m.setenv("GIT_COMMITTER_DATE", "2001-01-01T00:00:00Z")
                rival = ob.drain(src, rival_clone, "HEAD", tmp_path / "rival-sent.jsonl", [], push=True)
            assert rival["pushed"] is True
            return 1, "", "rejected: non-fast-forward"
        return real_git_try(repo, *args, **kw)

    monkeypatch.setattr(ob, "git_try", rejecting_git_try)
    ledger = tmp_path / "sent.jsonl"
    report = ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert report["published"] == [] and report["pushed"] is False
    assert [a["via"] for a in report["already_sent"]] == ["bus_tip"]
    assert git_raw(clone, "show", "origin/master:TRAPS.md").count(b"outbox:") == 1


def test_ls_remote_descendant_of_the_pushed_commit_is_a_success(tmp_path, monkeypatch):
    """B2. Another publisher advances the bus between our push and our ls-remote. Our commit is
    an ancestor of the remote tip, so the publication landed; equality would call it a failure."""
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"
    real_git = ob.git

    def racing_git(repo, *args, **kw):
        if args and args[0] == "ls-remote":
            _competitor_push(bare, tmp_path, "b")
        return real_git(repo, *args, **kw)

    monkeypatch.setattr(ob, "git", racing_git)
    report = ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert report["pushed"] is True and len(report["published"]) == 1
    assert git(bare, "rev-parse", "master") != report["commit"], "the competitor must have moved the tip"
    assert len(_ledger_rows(ledger)) == 1
    assert git_raw(bare, "show", "master:TRAPS.md").count(b"outbox:") == 2


def test_ls_remote_tip_that_lacks_the_pushed_commit_still_fails_verification(tmp_path, monkeypatch):
    """B2's guard: verification fails only when the pushed commit is genuinely not on the remote."""
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"
    real_git_try = ob.git_try

    def phantom_git_try(repo, *args, **kw):
        if args and args[0] == "push":
            return 0, "", ""  # claims success, pushes nothing
        return real_git_try(repo, *args, **kw)

    monkeypatch.setattr(ob, "git_try", phantom_git_try)
    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert excinfo.value.code == "PUSH_VERIFY_FAILED"
    assert not ledger.exists()


# ---------- hardening: refusal details name the class, never the matched value ----------

@pytest.mark.parametrize("name", list(LAW4_SAMPLES))
def test_law4_refusal_detail_is_the_class_alone(name):
    with pytest.raises(ob.Refusal) as excinfo:
        ob.screen_law4(LAW4_SAMPLES[name])
    assert excinfo.value.detail == name


def test_law4_refusal_does_not_echo_a_home_path_or_a_token():
    cases = (("### h\nfound at /Users/OtherPerson/notes\n", "OtherPerson"),
             ("### h\ntoken ghp_a1B2c3D4e5F6g7H8i9J0k1L2m3 was pasted\n", "ghp_a1B2"))
    for body, leaked in cases:
        with pytest.raises(ob.Refusal) as excinfo:
            ob.screen_law4(body)
        assert leaked not in str(excinfo.value)


# ---------- R14.1: a new trap filing is a card (bus RULINGS.md R14, packet 2 at 0c78890) ----------
#
# Named mutations for this block (each turns the named test red, then is reverted):
#   M6  make card_validator_on_bus() always return False  -> test_r14_trap_to_traps_md_is_refused_once_the_bus_carries_the_validator
#   M7  skip validate_cards_file() in drain                -> test_r14_card_the_validator_rejects_is_never_pushed
#   M8  re-raise the CARD_INVALID instead of refusing per card -> test_r14_card_the_validator_rejects_is_never_pushed, test_r14_one_invalid_card_is_refused_alone_and_the_rest_of_the_drain_publishes (the one whose docstring is M8) and test_r14_dry_run_also_reports_the_invalid_card_and_would_push_the_rest; the M9, M10, M11 and M12 tests below go red under it too
#   M9  judge each card alone (title + card) instead of tip + kept cards + card -> the two duplicate-id tests (M9 pending/pending, M10 pending/tip)
#   M11 the tip's own cards file is invalid / the per-card pass names nobody -> CARD_INVALID_UNATTRIBUTED for the set, never a raise
#   M12 delete the `candidates = [...]` filter after a per-card refusal -> CARD_PASS_NOT_SHRINKING (a Refusal, never a hang)

CARDS = "specs/mlv-app/cards.md"
FIXTURE_DIR = Path(__file__).resolve().parent / "fixtures" / "bus-validate-cards"
CARD_BODY = ("## mlv-app/example-card\n"
             "rule: the rule\n"
             "mechanism: the mechanism\n"
             "check: py -3 -m pytest tests/coordination -q\n"
             "supersedes: none\n"
             "evidence: measured\n")
needs_node = pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")


def add_validator(clone: Path) -> str:
    """Land R14 packet 2 on the fixture bus: tools/validate-cards.mjs (a byte copy of the bus's own)
    and a specs/mlv-app.md, so mlv-app is a fleet member on the validator's roster."""
    git(clone, "fetch", "-q", "origin")
    git(clone, "checkout", "-q", "--detach", "origin/master")
    (clone / "tools").mkdir(exist_ok=True)
    for name in ("validate-cards.mjs", "fleet-membership.mjs"):
        shutil.copyfile(FIXTURE_DIR / name, clone / "tools" / name)
    (clone / "specs").mkdir(exist_ok=True)
    (clone / "specs" / "mlv-app.md").write_text("# mlv-app\n", encoding="utf-8")
    git(clone, "add", "tools", "specs")
    git(clone, "commit", "-m", "R14 packet 2: card validator")
    git(clone, "push", "origin", "HEAD:refs/heads/master")
    return git(clone, "rev-parse", "HEAD")


def run_validator(checkout: Path) -> subprocess.CompletedProcess:
    return subprocess.run(["node", str(checkout / "tools" / "validate-cards.mjs"), "--bus", str(checkout),
                           "--file", str(checkout / CARDS), "--project", "mlv-app"],
                          capture_output=True, text=True, timeout=60)


def test_vendored_validator_is_byte_identical_to_the_bus_blobs():
    assert git(REPO_ROOT, "hash-object", str(FIXTURE_DIR / "validate-cards.mjs")) == "14c50e976cab9eb8faa9ca7e65a9f9d7bbee0fd3"
    assert git(REPO_ROOT, "hash-object", str(FIXTURE_DIR / "fleet-membership.mjs")) == "e325e616d2b0ddcb16da42a7fe2d1d1c6a9b8cf0"


def test_r14_cards_target_is_the_projects_own_cards_file_and_takes_only_a_card():
    assert ob.CARDS_TARGET == CARDS and CARDS in ob.TARGETS
    item = ob.parse_item(item_text(target=CARDS, body=CARD_BODY))
    assert ob.item_heading(item) == "## mlv-app/example-card"
    with pytest.raises(ob.Refusal) as excinfo:
        ob.parse_item(item_text(target=CARDS, body="### A TRAPS.md-style entry\nbody\n"))
    assert excinfo.value.code == "ITEM_BODY_NOT_A_CARD"
    with pytest.raises(ob.Refusal) as excinfo:
        ob.parse_item(item_text(target=CARDS, body=CARD_BODY.replace("## mlv-app/", "## agent-bridge/")))
    assert excinfo.value.code == "ITEM_BODY_NOT_A_CARD"


def test_r14_trap_to_traps_md_is_refused_once_the_bus_carries_the_validator(tmp_path, capsys):
    """M6. R14.1 took effect at the bus commit that landed tools/validate-cards.mjs: a new trap
    filing to TRAPS.md is refused, by name, and nothing reaches the bus."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-example.md")
    ledger = tmp_path / "sent.jsonl"
    before = git(bare, "rev-parse", "master")

    report = ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [
        ("doctrine-outbox/20261007-example.md", "R14_1_TRAP_FILING_IS_A_CARD")]
    assert "R14.1" in report["refused"][0]["detail"] and CARDS in report["refused"][0]["detail"]
    assert report["published"] == [] and report["pushed"] is False
    assert git(bare, "rev-parse", "master") == before
    assert not ledger.exists()

    rc = ob.main(["--repo", str(src), "drain", "--bus", str(clone), "--ref", "HEAD", "--ledger", str(ledger), "--push"])
    err = capsys.readouterr().err
    assert rc == 1
    assert "R14_1_TRAP_FILING_IS_A_CARD" in err and "R14.1" in err
    assert git(bare, "rev-parse", "master") == before


def test_r14_guard_is_keyed_on_the_bus_ref_not_the_clock(tmp_path):
    """The same kind of item, at the same wall-clock time: published to TRAPS.md while the bus
    ref lacks the validator (today's behaviour), refused once the bus ref carries it. An entry
    already on the bus stays already-sent, never refused, even with a lost ledger."""
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20261007-before.md", body="### Before the validator\nbody one\n")

    first = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    assert first["refused"] == []
    assert [p["target"] for p in first["published"]] == ["TRAPS.md"]

    add_validator(clone)
    add_item(src, "20261007-after.md", body="### After the validator\nbody two\n")
    second = ob.drain(src, clone, "HEAD", tmp_path / "sent-lost.jsonl", [], push=True)

    assert [(a["path"], a["via"]) for a in second["already_sent"]] == [("doctrine-outbox/20261007-before.md", "bus_tip")]
    assert [(r["path"], r["code"]) for r in second["refused"]] == [
        ("doctrine-outbox/20261007-after.md", "R14_1_TRAP_FILING_IS_A_CARD")]
    assert b"After the validator" not in git_raw(clone, "show", "origin/master:TRAPS.md")


@needs_node
def test_r14_trap_card_is_rendered_in_the_validator_format_and_published(tmp_path):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-card-one.md", target=CARDS, body=CARD_BODY)
    add_item(src, "20261007-card-two.md", target=CARDS,
             body=CARD_BODY.replace("example-card", "second-card").replace("rule: the rule", "- **Rule:** a bold-bullet rule"))
    traps_before = git_raw(clone, "show", "origin/master:TRAPS.md")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert report["refused"] == []
    assert [p["target"] for p in report["published"]] == [CARDS, CARDS]
    text = git_raw(clone, "show", f"{report['commit']}:{CARDS}").decode("utf-8")
    assert text.startswith("# mlv-app cards (R14.1; written only by mlv-app)\n\n## mlv-app/example-card\n")
    for p in report["published"]:
        assert text.count(f"- **Outbox:** outbox:{p['key']} mlv-app:") == 1
    assert "-->" not in text, "an HTML marker line is not a card field and the validator refuses it"
    assert git_raw(clone, "show", f"{report['commit']}:TRAPS.md") == traps_before
    assert not (clone / CARDS).exists(), "the bus clone's own working tree is never written"

    check = tmp_path / "check"
    subprocess.run(["git", "clone", "-q", str(bare), str(check)], check=True, capture_output=True, text=True)
    result = run_validator(check)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "2 card(s), 0 no-card line(s), 0 problem(s)" in result.stdout

    again = ob.drain(src, clone, "HEAD", tmp_path / "sent-lost.jsonl", [], push=True)
    assert again["published"] == [] and [a["via"] for a in again["already_sent"]] == ["bus_tip", "bus_tip"]


@needs_node
def test_r14_card_the_validator_rejects_is_never_pushed(tmp_path):
    """M7. The would-be cards file is validated by the bus tip's validate-cards.mjs in the drain's
    temp worktree before any push; a rejection refuses the publish."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-bad-card.md", target=CARDS, body=CARD_BODY.replace("evidence: measured\n", ""))
    before = git(bare, "rev-parse", "master")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [r["code"] for r in report["refused"]] == ["CARD_INVALID"]
    assert "missing field 'evidence'" in report["refused"][0]["detail"]
    assert report["published"] == [] and report["pushed"] is False
    assert git(bare, "rev-parse", "master") == before


OVERSIZED_CARD_BODY = CARD_BODY.replace("example-card", "oversized-card").replace("rule: the rule", "rule: " + "x" * 2100)


@needs_node
def test_r14_one_invalid_card_is_refused_alone_and_the_rest_of_the_drain_publishes(tmp_path, capsys):
    """M8. The cards file is validated for the whole batch; a rejection used to raise out of drain()
    and hold every other pending item. Now each card is judged on its own: the bad one is refused
    (CARD_INVALID, with the validator's message) and the valid card and the receipt still land."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-oversized.md", target=CARDS, body=OVERSIZED_CARD_BODY)
    add_item(src, "20261007-b-good-card.md", target=CARDS, body=CARD_BODY)
    add_item(src, "20261007-c-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")
    ledger = tmp_path / "sent.jsonl"

    report = ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [("doctrine-outbox/20261007-a-oversized.md", "CARD_INVALID")]
    assert "oversized-card" in report["refused"][0]["detail"] and "bytes" in report["refused"][0]["detail"]
    assert sorted((p["path"], p["target"]) for p in report["published"]) == [
        ("doctrine-outbox/20261007-b-good-card.md", CARDS), ("doctrine-outbox/20261007-c-receipt.md", "RECEIPTS.md")]
    assert report["pushed"] is True
    cards = git_raw(clone, "show", f"{report['commit']}:{CARDS}").decode("utf-8")
    assert "## mlv-app/example-card" in cards and "oversized-card" not in cards
    assert b"A receipt" in git_raw(clone, "show", f"{report['commit']}:RECEIPTS.md")
    check = tmp_path / "check"
    subprocess.run(["git", "clone", "-q", str(bare), str(check)], check=True, capture_output=True, text=True)
    result = run_validator(check)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "1 card(s), 0 no-card line(s), 0 problem(s)" in result.stdout
    assert len(ledger.read_text(encoding="utf-8").splitlines()) == 2, "only what landed is ledgered"

    # The refused card is never retried by this ledger, and the CLI exit stays non-zero while it is pending.
    rc = ob.main(["--repo", str(src), "drain", "--bus", str(clone), "--ref", "HEAD", "--ledger", str(ledger), "--push"])
    captured = capsys.readouterr()
    assert rc == 1 and "REFUSED doctrine-outbox/20261007-a-oversized.md: CARD_INVALID" in captured.err
    assert json.loads(captured.out)["published"] == []


@needs_node
def test_r14_dry_run_also_reports_the_invalid_card_and_would_push_the_rest(tmp_path):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-oversized.md", target=CARDS, body=OVERSIZED_CARD_BODY)
    add_item(src, "20261007-b-good-card.md", target=CARDS, body=CARD_BODY)
    before = git(bare, "rev-parse", "master")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=False)

    assert [r["code"] for r in report["refused"]] == ["CARD_INVALID"]
    assert [w["path"] for w in report["would_push"]] == ["doctrine-outbox/20261007-b-good-card.md"]
    assert report["pushed"] is False and git(bare, "rev-parse", "master") == before


def add_tip_cards(clone: Path, text: str) -> None:
    """Put a cards file on the fixture bus's tip (the cards that are already published)."""
    git(clone, "fetch", "-q", "origin")
    git(clone, "checkout", "-q", "--detach", "origin/master")
    (clone / "specs" / "mlv-app").mkdir(parents=True, exist_ok=True)
    (clone / CARDS).write_text(ob.CARDS_TITLE + text, encoding="utf-8", newline="\n")
    git(clone, "add", CARDS)
    git(clone, "commit", "-m", "tip cards")
    git(clone, "push", "origin", "HEAD:refs/heads/master")


SECOND_CARD_BODY = CARD_BODY.replace("example-card", "second-card")


@needs_node
def test_r14_a_pending_card_that_duplicates_a_pending_card_refuses_the_later_one_only(tmp_path):
    """M9. Two pending cards that pass alone but clash (duplicate id): the later-sorted is the one
    judged against (tip + the earlier pending card) and refused CARD_INVALID; the first, a third
    card and the receipt still publish. Nothing raises and nothing waits."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-card.md", target=CARDS, body=CARD_BODY)
    add_item(src, "20261007-b-card.md", target=CARDS, body=CARD_BODY.replace("the mechanism", "another mechanism"))
    add_item(src, "20261007-c-card.md", target=CARDS, body=SECOND_CARD_BODY)
    add_item(src, "20261007-d-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [("doctrine-outbox/20261007-b-card.md", "CARD_INVALID")]
    assert "duplicate card id" in report["refused"][0]["detail"]
    assert sorted(p["path"] for p in report["published"]) == [
        "doctrine-outbox/20261007-a-card.md", "doctrine-outbox/20261007-c-card.md", "doctrine-outbox/20261007-d-receipt.md"]
    cards = git_raw(clone, "show", f"{report['commit']}:{CARDS}").decode("utf-8")
    assert "the mechanism" in cards and "another mechanism" not in cards


@needs_node
def test_r14_a_pending_card_that_duplicates_a_card_already_on_the_tip_is_refused_alone(tmp_path, capsys):
    """M10. Sol's row: card X is already in the bus cards file; a pending card with the same id (a
    different body) passes a title-plus-card check but not tip-plus-card. It is refused per card,
    CARD_INVALID 'duplicate card id'; the valid card Y and the receipt publish; the exit stays 1."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    add_tip_cards(clone, CARD_BODY)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-dup-of-tip.md", target=CARDS, body=CARD_BODY.replace("the mechanism", "another mechanism"))
    add_item(src, "20261007-b-good-card.md", target=CARDS, body=SECOND_CARD_BODY)
    add_item(src, "20261007-c-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")
    ledger = tmp_path / "sent.jsonl"

    report = ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [("doctrine-outbox/20261007-a-dup-of-tip.md", "CARD_INVALID")]
    assert "duplicate card id" in report["refused"][0]["detail"]
    assert sorted((p["path"], p["target"]) for p in report["published"]) == [
        ("doctrine-outbox/20261007-b-good-card.md", CARDS), ("doctrine-outbox/20261007-c-receipt.md", "RECEIPTS.md")]
    assert report["pushed"] is True
    cards = git_raw(clone, "show", f"{report['commit']}:{CARDS}").decode("utf-8")
    assert cards.count("## mlv-app/example-card") == 1 and "another mechanism" not in cards and "## mlv-app/second-card" in cards
    assert b"A receipt" in git_raw(clone, "show", f"{report['commit']}:RECEIPTS.md")
    assert len(ledger.read_text(encoding="utf-8").splitlines()) == 2, "only what landed is ledgered"
    check = tmp_path / "check"
    subprocess.run(["git", "clone", "-q", str(bare), str(check)], check=True, capture_output=True, text=True)
    result = run_validator(check)
    assert result.returncode == 0, result.stdout + result.stderr

    rc = ob.main(["--repo", str(src), "drain", "--bus", str(clone), "--ref", "HEAD", "--ledger", str(ledger), "--push"])
    assert rc == 1 and "REFUSED doctrine-outbox/20261007-a-dup-of-tip.md: CARD_INVALID" in capsys.readouterr().err


@needs_node
def test_r14_a_cards_file_the_tip_already_fails_refuses_every_card_unattributed_and_still_ships_the_rest(tmp_path, capsys):
    """M11 (ruling B). The bus's own cards file is invalid, so no pending card can be blamed: every
    pending card is refused CARD_INVALID_UNATTRIBUTED (nothing is published into a file the
    validator rejects), the receipt still publishes, and the exit is non-zero."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    add_tip_cards(clone, CARD_BODY.replace("evidence: measured\n", ""))
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=SECOND_CARD_BODY)
    add_item(src, "20261007-b-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")
    cards_before = git_raw(clone, "show", "origin/master:" + CARDS)

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [("doctrine-outbox/20261007-a-good-card.md", "CARD_INVALID_UNATTRIBUTED")]
    assert "missing field 'evidence'" in report["refused"][0]["detail"]
    assert [p["path"] for p in report["published"]] == ["doctrine-outbox/20261007-b-receipt.md"]
    git(clone, "fetch", "-q", "origin")
    assert git_raw(clone, "show", "origin/master:" + CARDS) == cards_before
    rc = ob.main(["--repo", str(src), "drain", "--bus", str(clone), "--ref", "HEAD", "--ledger", str(tmp_path / "sent2.jsonl"), "--push"])
    assert rc == 1 and "CARD_INVALID_UNATTRIBUTED" in capsys.readouterr().err


@needs_node
def test_r14_an_invalid_set_no_single_card_explains_refuses_all_of_it_unattributed(tmp_path, monkeypatch):
    """M11 (ruling B). The batch fails and the per-card pass can name nobody (forced here): every card
    of the set is refused CARD_INVALID_UNATTRIBUTED instead of raising, and the receipt still ships."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-card.md", target=CARDS, body=CARD_BODY)
    add_item(src, "20261007-b-card.md", target=CARDS, body=CARD_BODY.replace("the mechanism", "another mechanism"))
    add_item(src, "20261007-c-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")
    monkeypatch.setattr(ob, "invalid_cards", lambda wt, tip, cards, *_bus: [])

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [
        ("doctrine-outbox/20261007-a-card.md", "CARD_INVALID_UNATTRIBUTED"),
        ("doctrine-outbox/20261007-b-card.md", "CARD_INVALID_UNATTRIBUTED")]
    assert "duplicate card id" in report["refused"][0]["detail"]
    assert [p["path"] for p in report["published"]] == ["doctrine-outbox/20261007-c-receipt.md"]
    assert CARDS not in git(clone, "ls-tree", "-r", "--name-only", report["commit"])


@needs_node
def test_r14_a_per_card_pass_that_removes_nothing_raises_instead_of_looping(tmp_path, monkeypatch):
    """M12. Each re-validation pass must remove at least one candidate. Here the per-card pass names a
    card that is not a candidate, so nothing shrinks: a typed Refusal, not a loop (the call counter
    bounds the test itself)."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-oversized.md", target=CARDS, body=OVERSIZED_CARD_BODY)
    before = git(bare, "rev-parse", "master")
    calls = []

    def stuck(wt, tip, cards, *_bus):
        calls.append(1)
        assert len(calls) < 5, "the drain looped"
        return [(dict(cards[0], key="not-a-candidate"), "CARD_INVALID", "x")]
    monkeypatch.setattr(ob, "invalid_cards", stuck)

    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert excinfo.value.code == "CARD_PASS_NOT_SHRINKING" and len(calls) == 1
    assert git(bare, "rev-parse", "master") == before


@needs_node
def test_r14_a_validator_failure_is_not_a_card_verdict_and_refuses_the_whole_set(tmp_path, monkeypatch):
    """Only exit 1 (INVALID) is a per-card verdict. Any other validator outcome publishes nothing."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)
    add_item(src, "20261007-b-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")
    before = git(bare, "rev-parse", "master")
    real_run, node = subprocess.run, ob.find_node()

    def run(cmd, *a, **kw):
        if cmd[0] == node:
            return subprocess.CompletedProcess(cmd, 2, "", "boom")
        return real_run(cmd, *a, **kw)
    monkeypatch.setattr(ob.subprocess, "run", run)

    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert excinfo.value.code == "CARD_VALIDATOR_FAILED"
    assert git(bare, "rev-parse", "master") == before


# Positive verdict, link guard, child env (card DOCTRINE-OUTBOX-VALIDATOR-POSITIVE-VERDICT-1). Guards for:
#   a  validate_cards_file accepts any exit 0                    -> the two stub-node tests
#   b  no mode/link guard on the cards path before the write      -> the 120000 / 160000 / 100755 tip test, the link-in-path tests
#   c  the validator child inherits NODE_OPTIONS / NODE_PATH      -> test_r14_the_validator_child_env_has_no_node_options_or_node_path
# Not adopted: vendoring and pinning the validator. MLV runs the fetched tip's own validator on purpose (R14.6).

def _stub_node(monkeypatch, stdout: str, returncode: int = 0, stderr: str = ""):
    real_run, node = subprocess.run, ob.find_node()

    def run(cmd, *a, **kw):
        if cmd[0] == node:
            return subprocess.CompletedProcess(cmd, returncode, stdout, stderr)
        return real_run(cmd, *a, **kw)
    monkeypatch.setattr(ob.subprocess, "run", run)


@needs_node
@pytest.mark.parametrize("stdout", [
    "",
    "[validate-cards] 1 file(s), 1 card(s), 0 no-card line(s), 1 problem(s).\n",
    "[validate-cards] 1 file(s), 1 card(s), 0 no-card line(s), 10 problem(s).\n",
    "all good, 0 problem(s)\n",
    "[validate-cards] 1 file(s), 1 card(s), 0 no-card line(s), 2 problem(s).\n",
    "[validate-cards] 1 file(s), not a card-count summary, 0 problem(s).\n",
    "[validate-cards] 1 file(s), x card(s), 0 no-card line(s), 0 problem(s).\n",
], ids=["silent", "one-problem", "ten-problems", "not-the-summary-line", "two-problems",
        "malformed-middle", "non-numeric-card-count"])
def test_r14_an_exit_zero_without_the_zero_problem_summary_is_a_validator_failure_not_a_pass(tmp_path, monkeypatch, stdout):
    """A node that exits 0 without running the validator's main prints nothing; a pass is exit 0 AND
    '[validate-cards] N file(s), N card(s), N no-card line(s), 0 problem(s).'. Anything else is CARD_VALIDATOR_FAILED, never
    CARD_INVALID (it is no verdict on any card) and nothing is pushed."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)
    before = git(bare, "rev-parse", "master")
    _stub_node(monkeypatch, stdout)

    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert excinfo.value.code == "CARD_VALIDATOR_FAILED" and excinfo.value.code != "CARD_INVALID"
    assert git(bare, "rev-parse", "master") == before
    assert not (tmp_path / "sent.jsonl").exists()


@needs_node
def test_r14_the_real_summary_grammar_with_zero_problems_is_a_pass(tmp_path, monkeypatch):
    """The full summary grammar of validate-cards.mjs, with 0 problems, publishes."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)
    before = git(bare, "rev-parse", "master")
    _stub_node(monkeypatch, "[validate-cards] 1 file(s), 1 card(s), 0 no-card line(s), 0 problem(s).\n")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [p["target"] for p in report["published"]] == [CARDS] and not report["refused"]
    assert git(bare, "rev-parse", "master") != before


@needs_node
def test_r14_the_stub_pass_shape_is_what_the_real_validator_prints(tmp_path):
    """The positive-verdict pattern is pinned to the vendored validator's real output."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    cards = tmp_path / "cards.md"
    cards.write_bytes((ob.CARDS_TITLE + CARD_BODY).encode("utf-8"))
    result = subprocess.run(["node", str(FIXTURE_DIR / "validate-cards.mjs"), "--bus", str(clone),
                             "--file", str(cards), "--project", "mlv-app"], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stdout + result.stderr
    assert ob.CARD_VALIDATOR_PASS_RE.search(result.stdout), result.stdout


def _tip_cards_entry(clone: Path, mode: str, content: str) -> None:
    """Land `specs/mlv-app/cards.md` on the fixture bus tip as an entry of the given git mode."""
    git(clone, "fetch", "-q", "origin")
    git(clone, "checkout", "-q", "--detach", "origin/master")
    blob = subprocess.run(["git", "-C", str(clone), "hash-object", "-w", "--stdin"], input=content, check=True,
                          capture_output=True, text=True).stdout.strip()
    git(clone, "update-index", "--add", "--cacheinfo", f"{mode},{blob},{CARDS}")
    git(clone, "commit", "-m", f"tip cards entry {mode}")
    git(clone, "push", "origin", "HEAD:refs/heads/master")


@needs_node
@pytest.mark.parametrize("mode", ["120000", "100755"])
def test_r14_a_cards_path_that_is_not_a_regular_100644_blob_at_the_tip_is_refused_and_nothing_is_written(tmp_path, mode):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    _tip_cards_entry(clone, mode, "../../elsewhere.md" if mode == "120000" else ob.CARDS_TITLE)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)
    add_item(src, "20261007-b-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")
    ledger = tmp_path / "sent.jsonl"

    report = ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [("doctrine-outbox/20261007-a-good-card.md", "CARDS_PATH_NOT_REGULAR_FILE")]
    assert mode in report["refused"][0]["detail"]
    assert [p["target"] for p in report["published"]] == ["RECEIPTS.md"], "the receipt is not held by the refused card"
    assert git(bare, "ls-tree", "master", "--", CARDS).startswith(f"{mode} "), "the cards entry itself is untouched"
    assert b"example-card" not in git_raw(bare, "show", f"master:{CARDS}")


@needs_node
def test_r14_a_gitlink_cards_entry_at_the_tip_is_refused(tmp_path):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    git(clone, "fetch", "-q", "origin")
    git(clone, "checkout", "-q", "--detach", "origin/master")
    git(clone, "update-index", "--add", "--cacheinfo", f"160000,{git(clone, 'rev-parse', 'HEAD')},{CARDS}")
    git(clone, "commit", "-m", "tip cards gitlink")
    git(clone, "push", "origin", "HEAD:refs/heads/master")
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [r["code"] for r in report["refused"]] == ["CARDS_PATH_NOT_REGULAR_FILE"] and report["published"] == []
    assert report["pushed"] is False


@needs_node
@pytest.mark.parametrize("link_path", ["specs", "specs/mlv-app"])
def test_r14_a_link_on_a_parent_of_the_cards_path_at_the_tip_is_a_per_item_refusal(tmp_path, link_path):
    """CoS r3 review, I7 (cards path): a link at `specs` or `specs/mlv-app` made ls-tree on the leaf return nothing,
    so the write-time guard aborted the whole drain; now only the card is refused, under its own code."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    git(clone, "fetch", "-q", "origin")
    git(clone, "checkout", "-q", "--detach", "origin/master")
    blob = subprocess.run(["git", "-C", str(clone), "hash-object", "-w", "--stdin"], input="../../elsewhere", check=True,
                          capture_output=True, text=True).stdout.strip()
    git(clone, "rm", "-r", "-q", "--cached", "--ignore-unmatch", link_path)  # index only: the link replaces a directory
    git(clone, "update-index", "--add", "--cacheinfo", f"120000,{blob},{link_path}")
    git(clone, "commit", "-m", f"tip link at {link_path}")
    git(clone, "push", "origin", "HEAD:refs/heads/master")
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)
    add_item(src, "20261007-b-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [("doctrine-outbox/20261007-a-good-card.md", "CARDS_PATH_IS_LINK")]
    assert link_path in report["refused"][0]["detail"] and "120000" in report["refused"][0]["detail"]
    assert [p["target"] for p in report["published"]] == ["RECEIPTS.md"], "the receipt is not held by the refused card"
    assert git(bare, "ls-tree", "master", "--", link_path).startswith("120000 "), "the link itself is untouched"


@needs_node
def test_r14_a_regular_file_on_a_parent_of_the_cards_path_at_the_tip_is_refused_as_not_a_directory(tmp_path):
    """CoS r4 review, N7 (cards path): a regular file at `specs` is a per-item refusal that says "not a directory"."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    git(clone, "fetch", "-q", "origin")
    git(clone, "checkout", "-q", "--detach", "origin/master")
    blob = subprocess.run(["git", "-C", str(clone), "hash-object", "-w", "--stdin"], input="just a file\n", check=True,
                          capture_output=True, text=True).stdout.strip()
    git(clone, "rm", "-r", "-q", "--cached", "--ignore-unmatch", "specs")  # index only: the file replaces a directory
    git(clone, "update-index", "--add", "--cacheinfo", f"100644,{blob},specs")
    git(clone, "commit", "-m", "tip regular file at specs")
    git(clone, "push", "origin", "HEAD:refs/heads/master")
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)
    add_item(src, "20261007-b-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [("doctrine-outbox/20261007-a-good-card.md", "CARDS_PATH_IS_LINK")]
    assert "not a directory: mode 100644" in report["refused"][0]["detail"]
    assert [p["target"] for p in report["published"]] == ["RECEIPTS.md"], "the receipt is not held by the refused card"
    assert git(bare, "ls-tree", "master", "--", "specs").startswith("100644 "), "the file itself is untouched"


def _make_dir_link(link: Path, target: Path) -> None:
    try:
        link.symlink_to(target, target_is_directory=True)
    except (OSError, NotImplementedError):
        if sys.platform != "win32":
            raise
        made = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)], capture_output=True, text=True)
        if made.returncode != 0:
            pytest.skip(f"cannot create a symlink or a junction here: {made.stderr or made.stdout}")


def test_r14_a_link_or_junction_on_the_way_to_the_cards_file_is_refused_never_followed(tmp_path):
    root, elsewhere = tmp_path / "wt", tmp_path / "elsewhere"
    (root / "specs").mkdir(parents=True)
    elsewhere.mkdir()
    ob.assert_no_link_in_path(root, CARDS)  # nothing there yet: fine
    _make_dir_link(root / "specs" / "mlv-app", elsewhere)

    with pytest.raises(ob.Refusal) as excinfo:
        ob.assert_no_link_in_path(root, CARDS)

    assert excinfo.value.code == "CARDS_PATH_IS_LINK" and "specs/mlv-app" in excinfo.value.detail
    assert list(elsewhere.iterdir()) == []


def test_r14_a_regular_cards_path_passes_the_link_check(tmp_path):
    (tmp_path / "specs" / "mlv-app").mkdir(parents=True)
    (tmp_path / CARDS).write_text("x", encoding="utf-8")
    ob.assert_no_link_in_path(tmp_path, CARDS)


@needs_node
def test_r14_the_drain_refuses_when_the_bus_worktree_cards_path_is_a_link(tmp_path, monkeypatch):
    """Even with a regular tip entry, a link in the drain's temp worktree is never written through."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)
    elsewhere = tmp_path / "elsewhere"
    elsewhere.mkdir()
    real_make = ob.make_temp_worktree

    def make(bus_repo, tip):
        wt = real_make(bus_repo, tip)
        (wt / "specs").mkdir(exist_ok=True)
        _make_dir_link(wt / "specs" / "mlv-app", elsewhere)
        return wt
    monkeypatch.setattr(ob, "make_temp_worktree", make)
    before = git(bare, "rev-parse", "master")

    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert excinfo.value.code == "CARDS_PATH_IS_LINK"
    assert list(elsewhere.iterdir()) == [] and git(bare, "rev-parse", "master") == before


@needs_node
def test_r14_the_validator_child_env_has_no_node_options_or_node_path(tmp_path, monkeypatch):
    """The validator runs with the parent env minus NODE_OPTIONS and NODE_PATH, and a named timeout;
    a real card still validates and publishes."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)
    monkeypatch.setenv("NODE_OPTIONS", "--require=./poison.js")
    monkeypatch.setenv("NODE_PATH", str(tmp_path / "poison"))
    monkeypatch.setenv("MLV_ENV_KEEP_PROBE", "kept")
    real_run, node, seen = subprocess.run, ob.find_node(), []

    def run(cmd, *a, **kw):
        if cmd[0] == node:
            seen.append(kw)
        return real_run(cmd, *a, **kw)
    monkeypatch.setattr(ob.subprocess, "run", run)

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert report["refused"] == [] and [p["target"] for p in report["published"]] == [CARDS]
    assert seen, "the validator child never ran"
    for kw in seen:
        assert kw["env"] is not None
        assert not {k.upper() for k in kw["env"]} & {"NODE_OPTIONS", "NODE_PATH"}
        assert kw["env"]["MLV_ENV_KEEP_PROBE"] == "kept"
        assert kw["timeout"] == ob.CARD_VALIDATOR_TIMEOUT_S == 120


def fail_cards_blob_reads(monkeypatch, fails):
    """Make `git cat-file blob <ref>:<cards file>` exit 128 (what git prints for a transient read
    failure, and also for a missing path) whenever fails(n, ref) holds, n counting these reads from 1.
    Every other git call, including the `ls-tree` that shows the file IS there, runs for real."""
    real_run, seen = subprocess.run, []

    def run(cmd, *a, **kw):
        if isinstance(cmd, list) and cmd[3:5] == ["cat-file", "blob"] and cmd[5].endswith(":" + CARDS):
            seen.append(cmd[5])
            if fails(len(seen), cmd[5].rsplit(":", 1)[0]):
                return subprocess.CompletedProcess(cmd, 128, b"", b"fatal: unable to read blob object (simulated)")
        return real_run(cmd, *a, **kw)
    monkeypatch.setattr(ob.subprocess, "run", run)
    return seen


@needs_node
@pytest.mark.parametrize("fails", [
    pytest.param(lambda n, ref: True, id="every-read"),
    pytest.param(lambda n, ref: ref == "HEAD", id="the-committed-copy-only"),
    pytest.param(lambda n, ref: n >= 3, id="the-per-card-trial-only"),
])
def test_r14_a_cards_blob_that_is_present_at_the_tip_but_unreadable_is_a_typed_refusal_not_unattributed(tmp_path, monkeypatch, fails):
    """The tip carries example-card and a pending card duplicates it, so the batch is invalid and the
    per-card trial must start from the tip's cards file. When that read fails (transiently, here
    simulated at the git call) it used to come back as b"": the trial started from a bare title and
    every card was refused CARD_INVALID_UNATTRIBUTED, blaming the cards for a read error. Now the drain
    stops on TIP_BLOB_READ_FAILED naming the ref and path, whichever of the three reads failed, and
    publishes nothing."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    add_tip_cards(clone, CARD_BODY)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-dup-of-tip.md", target=CARDS, body=CARD_BODY.replace("the mechanism", "another mechanism"))
    add_item(src, "20261007-b-second-card.md", target=CARDS, body=SECOND_CARD_BODY)
    add_item(src, "20261007-c-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")
    before = git(bare, "rev-parse", "master")
    ledger = tmp_path / "sent.jsonl"
    seen = fail_cards_blob_reads(monkeypatch, fails)

    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain(src, clone, "HEAD", ledger, [], push=True)

    assert excinfo.value.code == "TIP_BLOB_READ_FAILED" and excinfo.value.code != "CARD_INVALID_UNATTRIBUTED"
    assert CARDS in excinfo.value.detail and "unable to read blob object" in excinfo.value.detail
    assert seen, "the cards file was never read through git cat-file"
    assert git(bare, "rev-parse", "master") == before
    assert not ledger.exists()


@needs_node
def test_r14_the_cli_exits_1_naming_the_tip_blob_read_failure(tmp_path, monkeypatch, capsys):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    add_tip_cards(clone, CARD_BODY)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-dup-of-tip.md", target=CARDS, body=CARD_BODY.replace("the mechanism", "another mechanism"))
    fail_cards_blob_reads(monkeypatch, lambda n, ref: True)

    rc = ob.main(["--repo", str(src), "drain", "--bus", str(clone), "--ref", "HEAD", "--ledger", str(tmp_path / "sent.jsonl"), "--push"])

    err = capsys.readouterr().err
    assert rc == 1 and "TIP_BLOB_READ_FAILED" in err and "CARD_INVALID_UNATTRIBUTED" not in err


def test_cat_file_blob_tells_an_absent_path_from_a_failed_read(tmp_path):
    """Absent at a readable ref is b"" (a target missing at the tip counts as empty); everything else
    git cannot read as a blob raises TIP_BLOB_READ_FAILED instead of passing for an empty file."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)  # gives the tip a `tools` directory: a tree is present but is not a blob
    tip = git(clone, "rev-parse", "origin/master")
    assert ob.cat_file_blob(clone, tip, "TRAPS.md") == git_raw(clone, "show", f"{tip}:TRAPS.md") != b""
    assert ob.cat_file_blob(clone, tip, "specs/mlv-app/cards.md") == b""
    assert ob.cat_file_blob(clone, tip, "TRAPS.md/under-a-file") == b""
    for ref, path in ((tip, "tools"), ("0" * 40, "TRAPS.md"), ("no-such-ref", "TRAPS.md")):
        with pytest.raises(ob.Refusal) as excinfo:
            ob.cat_file_blob(clone, ref, path)
        assert excinfo.value.code == "TIP_BLOB_READ_FAILED" and path in excinfo.value.detail


@needs_node
def test_r14_a_cards_file_that_is_genuinely_absent_at_the_tip_still_starts_the_trial_from_a_bare_title(tmp_path, monkeypatch):
    """The other half of the split: no cards file at the tip is still b"" and the per-card trial still
    runs from the title, so two clashing first cards are judged CARD_INVALID per card exactly as before
    (never TIP_BLOB_READ_FAILED) and the receipt still ships."""
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    assert ob.cat_file_blob(clone, git(clone, "rev-parse", "origin/master"), CARDS) == b""
    src = init_source(tmp_path)
    add_item(src, "20261007-a-card.md", target=CARDS, body=CARD_BODY)
    add_item(src, "20261007-b-card.md", target=CARDS, body=CARD_BODY.replace("the mechanism", "another mechanism"))
    add_item(src, "20261007-c-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [(r["path"], r["code"]) for r in report["refused"]] == [("doctrine-outbox/20261007-b-card.md", "CARD_INVALID")]
    assert "duplicate card id" in report["refused"][0]["detail"]
    assert sorted(p["path"] for p in report["published"]) == ["doctrine-outbox/20261007-a-card.md", "doctrine-outbox/20261007-c-receipt.md"]
    assert report["pushed"] is True


def test_r14_card_without_a_validator_on_the_bus_is_refused_fail_closed(tmp_path):
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20261007-card.md", target=CARDS, body=CARD_BODY)
    before = git(bare, "rev-parse", "master")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [r["code"] for r in report["refused"]] == ["CARD_VALIDATOR_ABSENT"]
    assert "tools/validate-cards.mjs" in report["refused"][0]["detail"]
    assert report["published"] == [] and git(bare, "rev-parse", "master") == before


def test_r14_card_without_node_is_refused_fail_closed(tmp_path, monkeypatch):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-card.md", target=CARDS, body=CARD_BODY)
    before = git(bare, "rev-parse", "master")
    monkeypatch.setattr(ob, "find_node", lambda *_roots: None)

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [r["code"] for r in report["refused"]] == ["CARD_VALIDATOR_NODE_ABSENT"]
    assert report["published"] == [] and git(bare, "rev-parse", "master") == before


# Card DOCTRINE-OUTBOX-NODE-IDENTITY-1. Guards for: the validator's node resolved by a bare shutil.which
# (win32 searches the cwd first, so a planted node.exe wins), with no root exclusion and no cwd= on the child.
#   a  node resolved through the cwd                      -> test_node_planted_in_the_cwd_is_never_the_one_resolved
#   b  node accepted from inside the bus checkout         -> the two bus-checkout tests
#   c  an exception computing the exclusions passes/crashes -> the two could-not-check tests
#   d  a normal PATH node stops resolving                 -> test_a_normal_path_node_still_resolves
#   e  the child inherits the cwd                          -> test_the_validator_child_runs_in_a_fresh_empty_dir
# Not adopted: agent-bridge's R15 two-outcome matrix and its UNC --bus alias spellings; MLV passes bus paths it built itself.

def _plant_node(directory: Path) -> str:
    directory.mkdir(parents=True, exist_ok=True)
    stub = directory / ("node.exe" if sys.platform == "win32" else "node")
    stub.write_text("stub, never run\n", encoding="utf-8")
    stub.chmod(0o755)
    return str(stub)


def _quiet_cwd(tmp_path: Path, monkeypatch) -> None:
    """A cwd that holds no node and contains none of the test's other directories."""
    quiet = tmp_path / "quiet-cwd"
    quiet.mkdir()
    monkeypatch.chdir(quiet)


def _only_path(monkeypatch, *dirs) -> None:
    monkeypatch.setenv("PATH", os.pathsep.join(str(d) for d in dirs))
    monkeypatch.setenv("PATHEXT", ".exe;.cmd")


def test_node_planted_in_the_cwd_is_never_the_one_resolved(tmp_path, monkeypatch):
    cwd, real_bin = tmp_path / "cwd", tmp_path / "bin"
    _plant_node(cwd)
    real = _plant_node(real_bin)
    monkeypatch.chdir(cwd)
    _only_path(monkeypatch, real_bin)
    assert ob.find_node() == real
    _only_path(monkeypatch, cwd, real_bin)  # the cwd listed on PATH itself is excluded by identity too
    assert ob.find_node() == real
    _only_path(monkeypatch, ".", real_bin)  # ...and so is its relative spelling
    assert ob.find_node() == real


def test_node_only_in_the_cwd_is_refused_not_resolved(tmp_path, monkeypatch):
    cwd = tmp_path / "cwd"
    _plant_node(cwd)
    monkeypatch.chdir(cwd)
    _only_path(monkeypatch, cwd)
    with pytest.raises(ob.Refusal) as excinfo:
        ob.find_node()
    assert excinfo.value.code == "CARD_VALIDATOR_NODE_ABSENT"
    assert "cwd or a bus checkout" in excinfo.value.detail


def test_node_inside_the_bus_checkout_is_refused_when_it_is_the_only_one(tmp_path, monkeypatch):
    bus = tmp_path / "bus"
    _plant_node(bus / "tools" / "bin")  # inside, not at, the root: containment is judged, not equality
    _quiet_cwd(tmp_path, monkeypatch)
    _only_path(monkeypatch, bus / "tools" / "bin")
    with pytest.raises(ob.Refusal) as excinfo:
        ob.find_node(bus)
    assert excinfo.value.code == "CARD_VALIDATOR_NODE_ABSENT"
    assert "cwd or a bus checkout" in excinfo.value.detail


@pytest.mark.skipif(sys.platform != "win32", reason="the directory-link check uses a junction")
def test_a_junction_into_the_bus_checkout_does_not_launder_its_node(tmp_path, monkeypatch):
    bus, link = tmp_path / "bus", tmp_path / "link"
    _plant_node(bus)
    _make_dir_link(link, bus)
    _quiet_cwd(tmp_path, monkeypatch)
    _only_path(monkeypatch, link)
    with pytest.raises(ob.Refusal) as excinfo:
        ob.find_node(bus)
    assert excinfo.value.code == "CARD_VALIDATOR_NODE_ABSENT"


def test_the_drain_refuses_a_card_when_the_only_node_is_inside_the_bus_clone(tmp_path, monkeypatch):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-card.md", target=CARDS, body=CARD_BODY)
    before = git(bare, "rev-parse", "master")
    _plant_node(clone / "tools")
    # Keep git's own helpers (sh) reachable: every PATH entry without a node, then the clone's planted one.
    no_node = [d for d in os.environ["PATH"].split(os.pathsep) if d and not any(
        os.path.isfile(os.path.join(d, n)) for n in ("node", "node.exe", "node.cmd"))]
    _only_path(monkeypatch, *no_node, clone / "tools")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [r["code"] for r in report["refused"]] == ["CARD_VALIDATOR_NODE_ABSENT"]
    assert "cwd or a bus checkout" in report["refused"][0]["detail"]
    assert report["published"] == [] and git(bare, "rev-parse", "master") == before


def test_an_exception_computing_the_exclusions_is_could_not_check_not_a_crash_or_a_pass(tmp_path, monkeypatch):
    real_bin = tmp_path / "bin"
    _plant_node(real_bin)
    _only_path(monkeypatch, real_bin)

    def boom(*_roots):
        raise OSError("simulated: cannot read the cwd")
    monkeypatch.setattr(ob, "_node_exclusion_roots", boom)

    with pytest.raises(ob.Refusal) as excinfo:
        ob.find_node()
    assert excinfo.value.code == "CARD_VALIDATOR_NODE_COULD_NOT_CHECK"
    assert "OSError" in excinfo.value.detail


def test_an_unstatable_bus_root_is_could_not_check(tmp_path, monkeypatch):
    real_bin = tmp_path / "bin"
    _plant_node(real_bin)
    _only_path(monkeypatch, real_bin)
    with pytest.raises(ob.Refusal) as excinfo:
        ob.find_node(tmp_path / "no-such-bus-clone")
    assert excinfo.value.code == "CARD_VALIDATOR_NODE_COULD_NOT_CHECK"


def test_the_drain_reports_could_not_check_per_card_and_publishes_nothing(tmp_path, monkeypatch):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-card.md", target=CARDS, body=CARD_BODY)
    before = git(bare, "rev-parse", "master")

    def boom(*_roots):
        raise RuntimeError("simulated")
    monkeypatch.setattr(ob, "_node_exclusion_roots", boom)

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [r["code"] for r in report["refused"]] == ["CARD_VALIDATOR_NODE_COULD_NOT_CHECK"]
    assert report["published"] == [] and git(bare, "rev-parse", "master") == before


def test_a_normal_path_node_still_resolves(tmp_path, monkeypatch):
    real_bin = tmp_path / "bin"
    real = _plant_node(real_bin)
    _quiet_cwd(tmp_path, monkeypatch)
    _only_path(monkeypatch, tmp_path / "not-a-dir", real_bin)
    assert ob.find_node() == real
    elsewhere = tmp_path / "bus-elsewhere"
    elsewhere.mkdir()
    assert ob.find_node(elsewhere) == real
    _only_path(monkeypatch, tmp_path / "empty")
    assert ob.find_node() is None  # no node on PATH at all stays None, the existing NODE_ABSENT path


def test_a_relative_path_entry_resolves_to_an_absolute_node(tmp_path, monkeypatch):
    """A PATH entry that leaves the cwd ("../bin") must come back absolute: the child runs under another cwd,
    where a relative path names a different file than the one identity-checked here."""
    cwd = tmp_path / "cwd"
    cwd.mkdir()
    real = _plant_node(tmp_path / "bin")
    monkeypatch.chdir(cwd)
    _only_path(monkeypatch, os.path.join("..", "bin"))
    found = ob.find_node()
    assert found is not None and os.path.isabs(found)
    assert os.path.samefile(found, real)


def test_a_relative_path_entry_cannot_reach_a_bus_node_from_the_child_cwd(tmp_path, monkeypatch):
    """Sol r1 repro: the trusted node and the bus node sit under sibling dirs; "../bus/bin" is judged from the
    parent cwd and would resolve to the bus node's twin from the child's temp cwd. The value handed to
    subprocess.run must be absolute and the very file that was identity-checked."""
    cwd, bus = tmp_path / "project", tmp_path / "bus"
    cwd.mkdir()
    _plant_node(bus / "bin")
    real = _plant_node(tmp_path / "trusted" / "bin")
    wt = tmp_path / "wt"
    (wt / "tools").mkdir(parents=True)
    (wt / ob.CARD_VALIDATOR_REL).write_text("// never run\n", encoding="utf-8")
    cards = wt / "cards.md"
    cards.write_text("x\n", encoding="utf-8")
    monkeypatch.chdir(cwd)
    _only_path(monkeypatch, os.path.join("..", "trusted", "bin"))
    seen = []

    def run(cmd, *a, **kw):
        seen.append((cmd[0], kw.get("cwd")))
        return subprocess.CompletedProcess(cmd, 0, stdout="[validate-cards] 1 file(s), 1 card(s), 0 no-card line(s), 0 problem(s).\n", stderr="")
    monkeypatch.setattr(ob.subprocess, "run", run)

    ob.validate_cards_file(wt, cards, bus)

    assert len(seen) == 1
    handed, child_cwd = seen[0]
    assert os.path.isabs(handed), f"the validator interpreter was handed over relative: {handed!r}"
    assert os.path.samefile(handed, real)
    assert child_cwd is not None and os.path.realpath(child_cwd) != os.path.realpath(cwd)
    _only_path(monkeypatch, os.path.join("..", "bus", "bin"))  # the bus spelling itself is still refused
    with pytest.raises(ob.Refusal) as excinfo:
        ob.find_node(bus)
    assert excinfo.value.code == "CARD_VALIDATOR_NODE_ABSENT"


def test_a_node_file_symlink_into_the_bus_checkout_does_not_launder_it(tmp_path, monkeypatch):
    """_inside_any judges the realpath: an outside PATH dir whose `node` is a file symlink into the bus is refused."""
    bus = tmp_path / "bus"
    target = _plant_node(bus / "bin")
    outside = tmp_path / "outside"
    outside.mkdir()
    link = outside / ("node.exe" if sys.platform == "win32" else "node")
    try:
        link.symlink_to(target)
    except (OSError, NotImplementedError) as e:
        pytest.skip(f"cannot create a file symlink here (no privilege or unsupported): {e}")
    _quiet_cwd(tmp_path, monkeypatch)
    _only_path(monkeypatch, outside)
    with pytest.raises(ob.Refusal) as excinfo:
        ob.find_node(bus)
    assert excinfo.value.code == "CARD_VALIDATOR_NODE_ABSENT"
    assert "cwd or a bus checkout" in excinfo.value.detail


@needs_node
def test_the_validator_child_runs_in_a_fresh_empty_dir(tmp_path, monkeypatch):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-a-good-card.md", target=CARDS, body=CARD_BODY)
    real_run, node, seen = subprocess.run, ob.find_node(), []

    def run(cmd, *a, **kw):
        if cmd[0] == node:
            cwd = kw.get("cwd")
            # ancestry, not equality, judged while the dir still exists: the temp dir is nowhere inside the bus
            # checkout, and the checkout is nowhere inside the temp dir
            real_child = Path(os.path.realpath(cwd)) if cwd else None
            real_clone = Path(os.path.realpath(clone))
            inside_bus = real_child is not None and any(os.path.samefile(p, real_clone) for p in (real_child, *real_child.parents))
            bus_inside = real_child is not None and any(os.path.samefile(p, real_child) for p in (real_clone, *real_clone.parents))
            seen.append((cwd, os.listdir(cwd) if cwd else None, inside_bus, bus_inside))
        return real_run(cmd, *a, **kw)
    monkeypatch.setattr(ob.subprocess, "run", run)

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert report["refused"] == [] and [p["target"] for p in report["published"]] == [CARDS]
    assert seen, "the validator child never ran"
    for child_cwd, listing, inside_bus, bus_inside in seen:
        assert child_cwd is not None and listing == []
        assert os.path.realpath(child_cwd) != os.path.realpath(os.getcwd())
        assert not inside_bus, "the child's temp cwd is inside the bus checkout"
        assert not bus_inside, "the bus checkout is inside the child's temp cwd"
        assert not os.path.exists(child_cwd), "the child's temp cwd was not removed after the run"


def test_r14_receipts_and_rulings_keep_their_targets(tmp_path):
    bare, clone = init_bus(tmp_path)
    add_validator(clone)
    src = init_source(tmp_path)
    add_item(src, "20261007-receipt.md", target="RECEIPTS.md", kind="receipt", body="### A receipt\nbody\n")
    add_item(src, "20261007-ruling.md", target="RULINGS.md", kind="ruling", ratified_by="RULINGS.md#r14",
             body="### A ruling\nbody\n")

    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert report["refused"] == []
    assert sorted(p["target"] for p in report["published"]) == ["RECEIPTS.md", "RULINGS.md"]
    for kind in ("receipt", "ruling"):
        with pytest.raises(ob.Refusal) as excinfo:
            ob.parse_item(item_text(target=CARDS, kind=kind, ratified_by="RULINGS.md#r14", body=CARD_BODY))
        assert excinfo.value.code == "ITEM_CARD_NOT_A_TRAP"


# ---------- kernel filing: a wholesale filing on review/mlv-app-kernel-<date>, never master ----------
#
# Bus adjudications/factory-kernel/README.md and PROMPT-K s4-5: a kernel filing is committed on
# review/<project>-kernel-<YYYY-MM-DD> and pushed at once; ls-remote of that branch must equal the
# local tip; never master. The outbox route writes exactly two bus paths.

KF_DATE = "20261007"
KF_BRANCH = "review/mlv-app-kernel-2026-10-07"
KF_FILING = "project: mlv-app\nkernel: fleet-factory-kernel r5\n\nK1 | FIT | \"quote\" | evidence\n"
KF_BLOCK = "## 2026-10-07 KERNEL REFILE\n\nA block for the project's own spec.\n"
KF_SPEC_SEED = "# mlv-app\n\nold spec text\n"
OUTBOX_ENV = {"GIT_AUTHOR_NAME": ob.OUTBOX_IDENTITY_NAME, "GIT_AUTHOR_EMAIL": ob.OUTBOX_IDENTITY_EMAIL,
              "GIT_COMMITTER_NAME": ob.OUTBOX_IDENTITY_NAME, "GIT_COMMITTER_EMAIL": ob.OUTBOX_IDENTITY_EMAIL}


def init_kernel_bus(tmp_path: Path) -> tuple[Path, Path]:
    bare, clone = init_bus(tmp_path)
    (clone / "specs").mkdir()
    (clone / "specs" / "mlv-app.md").write_bytes(KF_SPEC_SEED.encode("utf-8"))
    git(clone, "add", "specs/mlv-app.md")
    git(clone, "commit", "-m", "seed project spec")
    git(clone, "push", "origin", "HEAD:refs/heads/master")
    return bare, clone


def add_kernel_filing(src: Path, date: str = KF_DATE, filing: str | None = KF_FILING, block: str | None = KF_BLOCK,
                      extra: dict[str, str] | None = None, commit: bool = True) -> Path:
    d = src / "doctrine-outbox" / "kernel-filing" / date
    d.mkdir(parents=True, exist_ok=True)
    files: dict[str, str] = {}
    if filing is not None:
        files["adjudications-factory-kernel-mlv-app.md"] = filing
    if block is not None:
        files["specs-mlv-app-block.md"] = block
    files.update(extra or {})
    for name, text in files.items():
        p = d / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(text.encode("utf-8"))
    if commit:
        git(src, "add", "--", f"doctrine-outbox/kernel-filing/{date}")
        git(src, "commit", "-m", f"kernel filing {date}")
    return d


def remote_heads(bare: Path) -> dict[str, str]:
    out = git(bare, "for-each-ref", "--format=%(refname) %(objectname)", "refs/heads/")
    return dict(line.split() for line in out.splitlines())


def test_kernel_filing_writes_only_the_two_paths_and_proves_the_push(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    ledger = tmp_path / "sent.jsonl"
    master_before = git(bare, "rev-parse", "master")

    report = ob.drain_kernel_filing(src, clone, "HEAD", ledger, [], push=True)

    assert report["refused"] == [] and report["pushed"] is True
    assert [p["branch"] for p in report["published"]] == [KF_BRANCH]
    head = report["published"][0]["bus_commit"]
    assert git(bare, "rev-parse", "master") == master_before, "master must never move"
    assert git(clone, "ls-remote", "origin", f"refs/heads/{KF_BRANCH}").split()[0] == head
    assert set(remote_heads(bare)) == {"refs/heads/master", f"refs/heads/{KF_BRANCH}"}
    changed = git(bare, "diff", "--name-only", master_before, head).splitlines()
    assert sorted(changed) == ["adjudications/factory-kernel/mlv-app.md", "specs/mlv-app.md"]
    assert git_raw(bare, "show", f"{head}:adjudications/factory-kernel/mlv-app.md") == KF_FILING.encode("utf-8")
    spec = git_raw(bare, "show", f"{head}:specs/mlv-app.md").decode("utf-8")
    assert spec.startswith(KF_SPEC_SEED + "\n" + KF_BLOCK)
    assert spec.count("<!-- outbox:") == 1
    ident = f"{ob.OUTBOX_IDENTITY_NAME} <{ob.OUTBOX_IDENTITY_EMAIL}>"
    assert git(bare, "log", "-1", "--format=%an <%ae>|%cn <%ce>", head) == f"{ident}|{ident}"
    rows = _ledger_rows(ledger)
    assert len(rows) == 1
    assert rows[0]["route"] == "kernel-filing" and rows[0]["target"] == KF_BRANCH
    assert rows[0]["bus_commit"] == rows[0]["ls_remote"] == head


def test_kernel_filing_dry_run_is_the_default_and_pushes_nothing(tmp_path, capsys):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    ledger = tmp_path / "sent.jsonl"
    before = remote_heads(bare)

    rc = ob.main(["--repo", str(src), "kernel-filing", "--bus", str(clone), "--ref", "HEAD", "--ledger", str(ledger)])

    assert rc == 0
    report = json.loads(capsys.readouterr().out)
    assert report["pushed"] is False and report["published"] == []
    assert [w["branch"] for w in report["would_push"]] == [KF_BRANCH]
    assert remote_heads(bare) == before
    assert not ledger.exists()


def test_kernel_filing_without_a_spec_block_writes_the_filing_alone(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src, block=None)
    master = git(bare, "rev-parse", "master")
    report = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    head = report["published"][0]["bus_commit"]
    assert git(bare, "diff", "--name-only", master, head).splitlines() == ["adjudications/factory-kernel/mlv-app.md"]


@pytest.mark.parametrize("extra", [
    {"notes.md": "a third file\n"},
    {"sub/adjudications-factory-kernel-mlv-app.md": "nested\n"},
])
def test_kernel_filing_refuses_an_extra_source_path(tmp_path, extra):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src, extra=extra)
    before = remote_heads(bare)

    report = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [r["code"] for r in report["refused"]] == ["KERNEL_FILING_EXTRA_PATH"]
    assert report["published"] == [] and remote_heads(bare) == before


def test_kernel_filing_refuses_a_date_without_the_filing(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src, filing=None)
    report = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    assert [r["code"] for r in report["refused"]] == ["KERNEL_FILING_MISSING"]


def test_kernel_filing_refuses_a_write_outside_the_two_paths(tmp_path, monkeypatch):
    """Belt and braces: if anything but the two destinations changes in the bus commit, the
    publish is refused before any push."""
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    before = remote_heads(bare)
    real_write = ob.write_kernel_files

    def sneaky_write(wt, *args):
        (wt / "RULINGS.md").write_text("# rewritten\n", encoding="utf-8")
        return real_write(wt, *args)

    monkeypatch.setattr(ob, "write_kernel_files", sneaky_write)
    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    assert excinfo.value.code == "KERNEL_FILING_PATH_REFUSED"
    assert remote_heads(bare) == before


@pytest.mark.parametrize("branch", [
    "master", "main", "refs/heads/master", "review/mlv-app-kernel-20261007", "review/conjugal-kernel-2026-10-07",
    "review/mlv-app-kernel-2026-10-07-2", "review/mlv-app-kernel-2026-10-07/../master",
])
def test_kernel_filing_refuses_master_or_any_foreign_branch(branch):
    with pytest.raises(ob.Refusal) as excinfo:
        ob.assert_kernel_branch(branch)
    assert excinfo.value.code == "KERNEL_BRANCH_REFUSED"


def test_kernel_filing_cli_cannot_name_a_branch_or_a_path(tmp_path):
    ob.build_parser().parse_args(["kernel-filing", "--bus", str(tmp_path)])
    for flag in ("--branch", "--target", "--path"):
        with pytest.raises(SystemExit):
            ob.build_parser().parse_args(["kernel-filing", "--bus", str(tmp_path), flag, "master"])


@pytest.mark.parametrize("date,branch", [
    ("20261007", "review/mlv-app-kernel-2026-10-07"),
    ("20260914", "review/mlv-app-kernel-2026-09-14"),
    ("2026107", None), ("20261340", None), ("2026-10-07", None), ("..", None),
])
def test_kernel_branch_name_pattern(date, branch):
    if branch is None:
        with pytest.raises(ob.Refusal) as excinfo:
            ob.kernel_branch(date)
        assert excinfo.value.code == "KERNEL_FILING_BAD_DATE"
    else:
        assert ob.kernel_branch(date) == branch
        ob.assert_kernel_branch(branch)


def test_kernel_filing_bad_date_dir_is_refused_and_pushes_nothing(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src, date="20261399")
    before = remote_heads(bare)
    report = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    assert [r["code"] for r in report["refused"]] == ["KERNEL_FILING_BAD_DATE"]
    assert remote_heads(bare) == before


def test_kernel_filing_rerun_is_a_noop_by_ledger_and_by_bus(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    ledger = tmp_path / "sent.jsonl"
    first = ob.drain_kernel_filing(src, clone, "HEAD", ledger, [], push=True)
    heads = remote_heads(bare)

    second = ob.drain_kernel_filing(src, clone, "HEAD", ledger, [], push=True)
    assert second["published"] == [] and second["pushed"] is False
    assert [a["via"] for a in second["already_sent"]] == ["ledger"]

    fresh_clone = tmp_path / "bus-fresh-clone"
    subprocess.run(["git", "clone", str(bare), str(fresh_clone)], check=True, capture_output=True, text=True)
    lost = tmp_path / "sent-lost.jsonl"
    third = ob.drain_kernel_filing(src, fresh_clone, "HEAD", lost, [], push=True)
    assert third["published"] == [] and third["pushed"] is False
    assert [a["via"] for a in third["already_sent"]] == ["bus_branch"]
    assert remote_heads(bare) == heads
    assert [r["bus_commit"] for r in _ledger_rows(lost)] == [first["published"][0]["bus_commit"]]


def test_kernel_filing_revision_fast_forwards_our_branch_without_duplicating_the_block(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    first = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    old_tip = first["published"][0]["bus_commit"]
    add_kernel_filing(src, filing=KF_FILING + "K2 | FIT | \"q\" | revised\n")

    second = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    new_tip = second["published"][0]["bus_commit"]
    assert git(bare, "rev-parse", f"{new_tip}^") == old_tip, "a revision is a fast-forward of our branch"
    assert git(bare, "diff", "--name-only", old_tip, new_tip).splitlines() == ["adjudications/factory-kernel/mlv-app.md"]
    assert git_raw(bare, "show", f"{new_tip}:specs/mlv-app.md").count(b"<!-- outbox:") == 1


def test_kernel_filing_refuses_a_branch_that_is_not_ours(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    other = tmp_path / "steward-clone"
    subprocess.run(["git", "clone", str(bare), str(other)], check=True, capture_output=True, text=True)
    (other / "note.md").write_text("steward note\n", encoding="utf-8")
    git(other, "add", "note.md")
    git(other, "commit", "-m", "steward commit")
    git(other, "push", "origin", f"HEAD:refs/heads/{KF_BRANCH}")
    src = init_source(tmp_path)
    add_kernel_filing(src)
    before = remote_heads(bare)

    report = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [r["code"] for r in report["refused"]] == ["KERNEL_BRANCH_NOT_OURS"]
    assert remote_heads(bare) == before


def test_kernel_filing_reads_committed_bytes_only(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    d = add_kernel_filing(src)
    add_kernel_filing(src, date="20261008", commit=False)  # never committed: invisible
    (d / "adjudications-factory-kernel-mlv-app.md").write_text("UNCOMMITTED EDIT\n", encoding="utf-8")

    report = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    assert [p["branch"] for p in report["published"]] == [KF_BRANCH]
    head = report["published"][0]["bus_commit"]
    assert git_raw(bare, "show", f"{head}:adjudications/factory-kernel/mlv-app.md") == KF_FILING.encode("utf-8")


def test_kernel_filing_ls_remote_mismatch_fails_loud(tmp_path, monkeypatch):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    ledger = tmp_path / "sent.jsonl"
    real_git_try = ob.git_try

    def phantom_git_try(repo, *args, **kw):
        if args and args[0] == "push":
            return 0, "", ""  # claims success, pushes nothing
        return real_git_try(repo, *args, **kw)

    monkeypatch.setattr(ob, "git_try", phantom_git_try)
    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain_kernel_filing(src, clone, "HEAD", ledger, [], push=True)
    assert excinfo.value.code == "PUSH_VERIFY_FAILED"
    assert not ledger.exists()


def test_kernel_filing_non_fast_forward_retries_from_the_new_tip(tmp_path, monkeypatch):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    first = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent-a.jsonl", [], push=True)
    add_kernel_filing(src, filing=KF_FILING + "revised\n")
    rival = tmp_path / "rival-clone"
    # Pinned in the clone's own config: the host's global autocrlf would leave a CRLF checkout that
    # the helper's `-c core.autocrlf=false` then reads as local changes.
    subprocess.run(["git", "clone", "-c", "core.autocrlf=false", str(bare), str(rival)],
                   check=True, capture_output=True, text=True)
    real_make, calls = ob.make_temp_worktree, {"n": 0}

    def racing_make(bus_repo, tip):
        calls["n"] += 1
        if calls["n"] == 1:  # another run of this outbox lands on our branch first
            git(rival, "checkout", "-q", "-b", "k", f"origin/{KF_BRANCH}")
            (rival / "adjudications" / "factory-kernel" / "mlv-app.md").write_text("rival revision\n", encoding="utf-8")
            git(rival, "add", "adjudications/factory-kernel/mlv-app.md")
            git(rival, "commit", "-m", "rival", env=OUTBOX_ENV)
            git(rival, "push", "origin", f"HEAD:refs/heads/{KF_BRANCH}")
        return real_make(bus_repo, tip)

    monkeypatch.setattr(ob, "make_temp_worktree", racing_make)
    report = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent-b.jsonl", [], push=True)

    assert calls["n"] == 2 and report["pushed"] is True
    tip = report["published"][0]["bus_commit"]
    assert git(bare, "rev-parse", f"refs/heads/{KF_BRANCH}") == tip
    git(bare, "merge-base", "--is-ancestor", first["published"][0]["bus_commit"], tip)
    assert git_raw(bare, "show", f"{tip}:adjudications/factory-kernel/mlv-app.md") == (KF_FILING + "revised\n").encode("utf-8")


def test_kernel_filing_law4_screen_refuses_without_a_word_cap(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src, filing=KF_FILING + ("word " * 2000) + "\nsee .claude-state/RESUME.md\n")
    before = remote_heads(bare)
    report = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    assert report["refused"] == [{"path": f"doctrine-outbox/kernel-filing/{KF_DATE}", "code": "LAW4_REFUSED",
                                  "detail": "board private state dir"}]
    assert remote_heads(bare) == before
    long_clean = add_kernel_filing(src, filing=KF_FILING + ("word " * 2000) + "\n")
    assert long_clean.is_dir()
    report = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    assert report["refused"] == [] and report["pushed"] is True, "a kernel filing has no 450-word cap"


def test_kernel_filing_subtree_is_not_an_outbox_item(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    add_kernel_filing(src)
    report = ob.drain(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=False)
    assert report["refused"] == []
    assert [w["path"] for w in report["would_push"]] == ["doctrine-outbox/20260925-example.md"]


def assert_shipped_kernel_filings(root: Path) -> None:
    dates = sorted(root.iterdir()) if root.is_dir() else []
    assert dates, f"no kernel filing shipped under {root}"
    for d in dates:
        ob.kernel_branch(d.name)
        names = sorted(p.relative_to(d).as_posix() for p in d.rglob("*") if p.is_file())
        assert "adjudications-factory-kernel-mlv-app.md" in names, names
        assert set(names) <= {"adjudications-factory-kernel-mlv-app.md", "specs-mlv-app-block.md"}, names
        for name in names:
            text = (d / name).read_text(encoding="utf-8")
            assert text.strip(), f"{d.name}/{name} is empty"
            ob.screen_law4(text, [], word_cap=None)


def test_shipped_kernel_filings_are_well_formed_and_screen_clean():
    """Every kernel filing committed in this checkout has the fixed shape and passes the Law-4
    screen, so the first kernel-filing drain cannot refuse it."""
    assert_shipped_kernel_filings(REPO_ROOT / "doctrine-outbox" / "kernel-filing")


@pytest.mark.parametrize("layout", ["absent", "empty"])
def test_shipped_kernel_filing_guard_fails_when_the_payload_is_missing(tmp_path, layout):
    root = tmp_path / "kernel-filing"
    if layout == "empty":
        root.mkdir()
    with pytest.raises(AssertionError):
        assert_shipped_kernel_filings(root)


@pytest.mark.parametrize("filing,block,empty", [
    ("", KF_BLOCK, "adjudications-factory-kernel-mlv-app.md"),
    (" \n\t\n", KF_BLOCK, "adjudications-factory-kernel-mlv-app.md"),
    (KF_FILING, "\n\n", "specs-mlv-app-block.md"),
])
def test_kernel_filing_refuses_an_empty_filing_or_block_before_any_write(tmp_path, monkeypatch, filing, block, empty):
    """An empty committed filing would rewrite the bus adjudication wholesale to zero bytes."""
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src, filing=filing, block=block)
    ledger = tmp_path / "sent.jsonl"
    before = remote_heads(bare)
    monkeypatch.setattr(ob, "make_temp_worktree", lambda *a: pytest.fail("no worktree for an empty filing"))

    report = ob.drain_kernel_filing(src, clone, "HEAD", ledger, [], push=True)

    assert report["refused"] == [{"path": f"doctrine-outbox/kernel-filing/{KF_DATE}",
                                  "code": "KERNEL_FILING_EMPTY", "detail": empty}]
    assert report["published"] == [] and report["pushed"] is False
    assert remote_heads(bare) == before and not ledger.exists()


def test_write_kernel_files_refuses_an_empty_filing_at_the_sink(tmp_path):
    """The one function that writes the bus adjudication refuses blank bytes on its own."""
    dest = tmp_path / ob.KERNEL_FILING_DEST
    dest.parent.mkdir(parents=True)
    dest.write_bytes(b"existing adjudication\n")
    with pytest.raises(ob.Refusal) as excinfo:
        ob.write_kernel_files(tmp_path, {"filing": b" \r\n", "block": None, "block_key": None}, b"")
    assert excinfo.value.code == "KERNEL_FILING_EMPTY"
    assert dest.read_bytes() == b"existing adjudication\n"


def _rival_push(bare: Path, tmp_path: Path, text: str) -> str:
    """Another run of this outbox lands commit C on the review branch."""
    rival = tmp_path / f"rival-{len(list(tmp_path.glob('rival-*')))}"
    subprocess.run(["git", "clone", "-c", "core.autocrlf=false", str(bare), str(rival)],
                   check=True, capture_output=True, text=True)
    git(rival, "checkout", "-q", "-b", "k", f"origin/{KF_BRANCH}")
    (rival / "adjudications" / "factory-kernel" / "mlv-app.md").write_text(text, encoding="utf-8")
    git(rival, "add", "adjudications/factory-kernel/mlv-app.md")
    git(rival, "commit", "-m", "rival", env=OUTBOX_ENV)
    git(rival, "push", "origin", f"HEAD:refs/heads/{KF_BRANCH}")
    return git(rival, "rev-parse", "HEAD")


def _lossy_push(monkeypatch):
    """Every push lands but reports failure: the acknowledgement is lost."""
    real_git_try = ob.git_try

    def lossy(repo, *args, **kw):
        rc, out, err = real_git_try(repo, *args, **kw)
        if args and args[0] == "push" and rc == 0:
            return 1, out, "fatal: the remote end hung up unexpectedly"
        return rc, out, err
    monkeypatch.setattr(ob, "git_try", lossy)


def test_kernel_filing_lost_ack_that_landed_is_published_after_ls_remote(tmp_path, monkeypatch):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    ledger = tmp_path / "sent.jsonl"
    _lossy_push(monkeypatch)

    report = ob.drain_kernel_filing(src, clone, "HEAD", ledger, [], push=True)

    tip = git(bare, "rev-parse", f"refs/heads/{KF_BRANCH}")
    assert report["pushed"] is True and [p["bus_commit"] for p in report["published"]] == [tip]
    assert [(r["bus_commit"], r["ls_remote"]) for r in _ledger_rows(ledger)] == [(tip, tip)]


def test_kernel_filing_lost_ack_then_a_rival_tip_is_refused_with_no_sent_row(tmp_path, monkeypatch):
    """B lands but its ack is lost; the retry fetches B; C lands before the no-change branch
    certifies B. Publication of B must not be claimed: ls-remote is C."""
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    ledger = tmp_path / "sent.jsonl"
    _lossy_push(monkeypatch)
    real_write, calls, rival = ob.write_kernel_files, {"n": 0}, {}

    def write_then_race(*args):
        calls["n"] += 1
        changed = real_write(*args)
        if calls["n"] == 2:  # the retry, on fetched B
            assert changed is False
            rival["c"] = _rival_push(bare, tmp_path, "rival revision C\n")
        return changed

    monkeypatch.setattr(ob, "write_kernel_files", write_then_race)
    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain_kernel_filing(src, clone, "HEAD", ledger, [], push=True)

    assert excinfo.value.code == "PUSH_VERIFY_FAILED"
    assert rival["c"] in excinfo.value.detail
    assert git(bare, "rev-parse", f"refs/heads/{KF_BRANCH}") == rival["c"]
    assert not ledger.exists()


def test_kernel_filing_bus_branch_noop_is_refused_when_the_tip_moves(tmp_path, monkeypatch):
    """The no-change branch on a fresh clone (lost ledger) also ends with ls-remote equality."""
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent-a.jsonl", [], push=True)
    real_write = ob.write_kernel_files

    def write_then_race(*args):
        changed = real_write(*args)
        _rival_push(bare, tmp_path, "rival revision C\n")
        return changed

    monkeypatch.setattr(ob, "write_kernel_files", write_then_race)
    lost = tmp_path / "sent-lost.jsonl"
    with pytest.raises(ob.Refusal) as excinfo:
        ob.drain_kernel_filing(src, clone, "HEAD", lost, [], push=True)
    assert excinfo.value.code == "PUSH_VERIFY_FAILED"
    assert not lost.exists()


def test_kernel_filing_key_is_content_only_not_source_commit(tmp_path):
    """Identical filing and block bytes under different source commits are the same filing."""
    a = init_source(tmp_path, name="source-a")
    add_kernel_filing(a)
    b = init_source(tmp_path, name="source-b")
    git(b, "commit", "--allow-empty", "-m", "an unrelated commit first")
    add_kernel_filing(b)
    fa, fb = ob.load_kernel_filings(a, "HEAD")[0], ob.load_kernel_filings(b, "HEAD")[0]
    assert fa["src"] != fb["src"]
    assert fa["key"] == fb["key"] and fa["block_key"] == fb["block_key"]


def test_kernel_filing_same_date_block_revision_replaces_the_block(tmp_path):
    bare, clone = init_kernel_bus(tmp_path)
    src = init_source(tmp_path)
    add_kernel_filing(src)
    first = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)
    old_tip = first["published"][0]["bus_commit"]
    revised = KF_BLOCK.replace("A block", "A revised block")
    add_kernel_filing(src, block=revised)

    second = ob.drain_kernel_filing(src, clone, "HEAD", tmp_path / "sent.jsonl", [], push=True)

    new_tip = second["published"][0]["bus_commit"]
    assert git(bare, "rev-parse", f"{new_tip}^") == old_tip
    assert git(bare, "diff", "--name-only", old_tip, new_tip).splitlines() == ["specs/mlv-app.md"]
    spec = git_raw(bare, "show", f"{new_tip}:specs/mlv-app.md").decode("utf-8")
    assert spec.startswith(KF_SPEC_SEED + "\n" + revised)
    assert "A block for" not in spec and spec.count("<!-- outbox:") == 1


# ---------- validate / check-commits judge the card the drain will actually append ----------
#
# Named mutations for this block (each turns the named tests red, then is reverted):
#   M13 drop the rendered-card check from cmd_validate        -> the over-limit validate tests
#   M14 drop the rendered-card check from check_commit        -> test_check_commits_lists_an_item_whose_rendered_card_is_over_the_limit
#   M15 count the bare body instead of the rendered block     -> test_validate_accepts_a_card_exactly_at_the_rendered_limits (the +1 case passes)

def _vendored_card_limits() -> tuple[int, int]:
    text = (FIXTURE_DIR / "validate-cards.mjs").read_text(encoding="utf-8")
    lines = int(re.search(r"export const MAX_CARD_LINES = (\d+);", text).group(1))
    size = int(re.search(r"export const MAX_CARD_BYTES = (\d+);", text).group(1))
    return lines, size


def _rendered_card_size(body: str) -> tuple[int, int]:
    """(lines, bytes) of the block the drain appends, counted the way the bus validator counts a card."""
    _key, block = ob.render_block({"meta": {"target": CARDS}, "body": body}, "0" * 40)
    rows = block.strip("\n").split("\n")
    return len(rows), len("\n".join(rows).encode("utf-8"))


def _card_with_rendered_bytes(target_bytes: int) -> str:
    """A card whose RENDERED size is exactly target_bytes (one padded note line)."""
    base = CARD_BODY + "- **Note:** "
    pad = target_bytes - _rendered_card_size(base)[1]
    assert pad >= 0
    return base + "x" * pad + "\n"


def _card_with_rendered_lines(n_lines: int) -> str:
    body = CARD_BODY
    while _rendered_card_size(body)[0] < n_lines:
        body += f"- **Note:** line {_rendered_card_size(body)[0]}\n"
    assert _rendered_card_size(body)[0] == n_lines
    return body


def _write_card_item(directory: Path, body: str, name: str = "20261009-a-card.md") -> Path:
    path = directory / name
    path.write_text(item_text(target=CARDS, body=body), encoding="utf-8")
    return path


def test_card_limits_are_the_vendored_bus_validators():
    assert (ob.MAX_CARD_LINES, ob.MAX_CARD_BYTES) == _vendored_card_limits()


def test_validate_refuses_a_card_in_limits_bare_but_over_in_bytes_once_rendered(tmp_path, capsys):
    _max_lines, max_bytes = _vendored_card_limits()
    body = _card_with_rendered_bytes(max_bytes + 1)
    assert len(body.rstrip("\n").encode("utf-8")) <= max_bytes < _rendered_card_size(body)[1]
    item = _write_card_item(tmp_path, body)
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 1
    err = capsys.readouterr().err
    assert "CARD_INVALID" in err and f"{max_bytes + 1} bytes" in err and f"limit is {max_bytes}" in err


def test_validate_refuses_a_card_in_limits_bare_but_over_in_lines_once_rendered(tmp_path, capsys):
    max_lines, _max_bytes = _vendored_card_limits()
    body = _card_with_rendered_lines(max_lines + 1)
    assert len(body.rstrip("\n").split("\n")) == max_lines
    item = _write_card_item(tmp_path, body)
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 1
    err = capsys.readouterr().err
    assert "CARD_INVALID" in err and f"{max_lines + 1} lines" in err and f"limit is {max_lines}" in err


def test_validate_accepts_a_card_exactly_at_the_rendered_limits(tmp_path, capsys):
    """No false refusal: the boundary is the rendered size, computed from render_block's real overhead."""
    max_lines, max_bytes = _vendored_card_limits()
    at_bytes = _write_card_item(tmp_path, _card_with_rendered_bytes(max_bytes), "20261009-at-bytes.md")
    at_lines = _write_card_item(tmp_path, _card_with_rendered_lines(max_lines), "20261009-at-lines.md")
    assert ob.main(["--repo", str(tmp_path), "validate", str(at_bytes), str(at_lines)]) == 0
    over = _write_card_item(tmp_path, _card_with_rendered_bytes(max_bytes + 1), "20261009-over-by-one.md")
    assert ob.main(["--repo", str(tmp_path), "validate", str(over)]) == 1
    assert capsys.readouterr().err.count("REFUSED") == 1


@pytest.mark.parametrize("wide", [False, True], ids=["ascii-pad", "two-byte-pad"])
def test_card_validator_passes_a_card_rendering_to_exactly_the_byte_limit_and_refuses_one_byte_more(wide):
    """G13(b): the byte limit, read from the vendored bus validator and never hard-coded, so it cannot drift unnoticed. Both sides
    are measured with the validator's own renderer (ob.render_block, the block the drain appends) and judged by the validator's
    own screen (ob.screen_rendered_card): a card of exactly the limit passes, one byte more is refused. The wide variant swaps
    two pad bytes for one two-byte character, so a count of characters instead of bytes would pass the 2001-byte card."""
    _max_lines, max_bytes = _vendored_card_limits()
    for size, passes in ((max_bytes, True), (max_bytes + 1, False)):
        body = _card_with_rendered_bytes(size)
        if wide:
            assert "xx" in body
            body = body.replace("xx", "é", 1)
        item = {"meta": {"target": CARDS, "source_commit": "PENDING"}, "body": body}
        assert _rendered_card_size(body)[1] == size, "the renderer is the measure of the card, not the body"
        if passes:
            ob.screen_rendered_card(item)
        else:
            with pytest.raises(ob.Refusal) as refused:
                ob.screen_rendered_card(item)
            assert refused.value.code == "CARD_INVALID" and f"{size} bytes" in str(refused.value)


def test_validate_does_not_apply_the_card_limit_to_other_targets(tmp_path):
    long_trap = tmp_path / "20261009-long-trap.md"
    long_trap.write_text(item_text(body="### heading\n" + "x" * 5000 + "\n"), encoding="utf-8")
    assert ob.main(["--repo", str(tmp_path), "validate", str(long_trap)]) == 0


def test_validate_judges_a_pending_card_at_the_full_width_source_commit(tmp_path):
    """PENDING resolves to a full commit at drain time; validate renders a 40-hex placeholder, so the
    marker width is the drain's worst case and a card at the limit under it is accepted."""
    _max_lines, max_bytes = _vendored_card_limits()
    item = tmp_path / "20261009-pending-card.md"
    item.write_text(item_text(target=CARDS, body=_card_with_rendered_bytes(max_bytes), source_commit="PENDING"),
                    encoding="utf-8")
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 0


def test_check_commits_lists_an_item_whose_rendered_card_is_over_the_limit(tmp_path):
    _max_lines, max_bytes = _vendored_card_limits()
    src, base = _range_repo(tmp_path)
    over_name, ok_name = "20261009-over-card.md", "20261009-ok-card.md"
    _commit(src, {f"doctrine-outbox/{over_name}": item_text(target=CARDS, body=_card_with_rendered_bytes(max_bytes + 1))},
            f"add an over-limit card\n\nDoctrine-Export: outbox {over_name}")
    _commit(src, {f"doctrine-outbox/{ok_name}": item_text(target=CARDS, body=_card_with_rendered_bytes(max_bytes))},
            f"add an in-limit card\n\nDoctrine-Export: outbox {ok_name}")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    assert len(failures) == 1
    (problems,) = failures.values()
    assert len(problems) == 1
    assert problems[0].startswith(f"DOCTRINE_EXPORT_OUTBOX_ITEM_INVALID: doctrine-outbox/{over_name}")
    assert "CARD_INVALID" in problems[0] and f"{max_bytes + 1} bytes" in problems[0]


# ---------- a card field key fused mid-line into another field is refused (DOCTRINE-OUTBOX-VALIDATE-FUSED-FIELD-KEY-1) ----------
#
# Grok G2 on #728: commit 06d1d11c's trap card ended its `mechanism:` line with "...Claude hooks.check: on a hot host,
# ..." -- the `check:` field key fused into the mechanism sentence -- and `validate` said OK. The bus validator reads
# a field only at the start of a line, so the fused key is prose to it and the card then fails (or loses a field)
# only after it merges. A known card field key followed by `:` anywhere after column 0 is now refused FIELD_KEY_FUSED.
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M17 start the fused-key scan at column 1 only (skip the rest of the line) -> the regression test and every adversarial case
#   M18 hand-copy a shorter CARD_FIELDS list                                  -> test_card_fields_are_the_vendored_bus_validators

# The mechanism line of 06d1d11c's card, verbatim (the defect: "Claude hooks.check: on a hot host, ...").
FUSED_CARD_BODY = (
    "## mlv-app/rg-files-hidden-over-temp-drives-kernel-time\n"
    "rule: locate a known file by its known path (Test-Path, or the run dir the lane itself wrote), never with "
    "`rg --files --hidden` rooted at %TEMP% or ~\\.claude. If a walk is unavoidable, root it at the narrowest sub-path, "
    "drop --hidden and -uu, cap it with `rg -j 2`, and use a timeout that kills the child, not only the tool call. "
    "For the owners of Codex lanes and pwsh -Command callers to adopt or distinguish.\n"
    "mechanism: those trees are huge and mostly hidden, and the walk is metadata syscalls, so it shows as kernel time, "
    "not user time. A lane prompt or tool that repeats it re-issues it after a kill. A Claude PreToolUse hook cannot "
    "stop it in a Codex lane, because Codex does not run Claude hooks.check: on a hot host, sample Get-Process rg twice "
    "10 s apart (TotalProcessorTime delta / 10 = cores), then read its command line once to see the root it walks.\n"
    "check: on a hot host, sample Get-Process rg twice 10 s apart (TotalProcessorTime delta / 10 = cores), then read "
    "its command line once to see the root it walks.\n"
    "supersedes: none\n"
    "evidence: reported\n"
    "- **Guard:** none yet (a Codex lane runs no Claude hook; the fix lives in each lane prompt or tool)\n"
)


def _vendored_card_fields() -> tuple[str, ...]:
    text = (FIXTURE_DIR / "validate-cards.mjs").read_text(encoding="utf-8")
    raw = re.search(r"export const CARD_FIELDS = \[([^\]]*)\];", text).group(1)
    return tuple(re.findall(r"'([a-z]+)'", raw))


def test_card_fields_are_the_vendored_bus_validators():
    assert ob.CARD_FIELDS == _vendored_card_fields()
    assert {"rule", "mechanism", "check", "supersedes", "evidence"} <= set(ob.CARD_FIELDS)


def test_validate_refuses_the_card_from_06d1d11c_whose_check_key_is_fused_into_the_mechanism_line(tmp_path, capsys):
    item = _write_card_item(tmp_path, FUSED_CARD_BODY)
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 1
    err = capsys.readouterr().err
    assert "FIELD_KEY_FUSED" in err and "'check:'" in err
    assert "card line 3" in err   # the mechanism line: the heading is line 1


def test_validate_accepts_the_same_card_once_the_fused_key_is_on_its_own_line(tmp_path):
    fixed = FUSED_CARD_BODY.replace("hooks.check: on a hot host", "hooks. Check on a hot host")
    assert fixed != FUSED_CARD_BODY
    item = _write_card_item(tmp_path, fixed)
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 0


@pytest.mark.parametrize("key", _vendored_card_fields())
@pytest.mark.parametrize("join", ["hooks.{key}: v", "x {key}: v", "end;{key}: v", "(see {key}: v)", "word{key}: v", "a -- {key}: v"])
def test_validate_refuses_every_known_field_key_after_the_first_position_of_a_line(tmp_path, capsys, key, join):
    fused = join.format(key=key)
    body = CARD_BODY.replace("rule: the rule\n", f"rule: the rule {fused}\n", 1)
    assert body != CARD_BODY
    item = _write_card_item(tmp_path, body)
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 1
    err = capsys.readouterr().err
    assert "FIELD_KEY_FUSED" in err and f"'{key}:'" in err and "card line 2" in err


@pytest.mark.parametrize("key", ["rule", "mechanism", "check", "supersedes", "evidence"])
def test_validate_refuses_a_field_key_fused_into_an_indented_continuation_line(tmp_path, capsys, key):
    body = CARD_BODY.replace("rule: the rule\n", f"rule: the rule\n  more words {key}: v\n", 1)
    item = _write_card_item(tmp_path, body)
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 1
    err = capsys.readouterr().err
    assert "FIELD_KEY_FUSED" in err and "card line 3" in err


def test_validate_does_not_refuse_prose_that_names_a_field_without_a_colon(tmp_path):
    body = CARD_BODY.replace(
        "rule: the rule\n",
        "rule: the rule of thumb: keep the check cheap and the evidence measured; supersedes nothing at 12:30 or "
        "http://x/y\n", 1)
    item = _write_card_item(tmp_path, body)
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 0


def test_validate_accepts_a_field_key_quoted_in_a_code_span_and_refuses_one_after_the_span(tmp_path, capsys):
    """Three committed cards (20261019/20261020/20261022) quote `touches/supersedes:` in a code span: a quoted
    literal, not a fused field. A key after the closed span is still fused."""
    quoted = CARD_BODY.replace(
        "mechanism: the mechanism\n",
        "mechanism: a `validate` refusal of a ruling candidate with no `touches/supersedes:` list; `check:` and `rule:` too\n", 1)
    assert quoted != CARD_BODY
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, quoted, "20261009-quoted.md"))]) == 0
    after = CARD_BODY.replace("mechanism: the mechanism\n", "mechanism: the `mechanism` check: fused after a span\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, after, "20261009-after-span.md"))]) == 1
    err = capsys.readouterr().err
    assert "FIELD_KEY_FUSED" in err and "'check:'" in err and "card line 3" in err
    unclosed = CARD_BODY.replace("rule: the rule\n", "rule: the rule ` then check: x\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, unclosed, "20261009-unclosed.md"))]) == 1


# Adversary pass r1 on 4ac14afa (sol): A1 code spans follow CommonMark (a run closes only on a run of the same length), A2 a
# bold label is matched the validator's way (whitespace-tolerant), A3 lines split on "\n" as the bus validator does.

@pytest.mark.parametrize("quoted", [
    "use ``check:`` as the label",             # A1: a double-backtick span is a quotation
    "use `x/check:` as the label",            # a path-like token ending in the key (the committed `touches/supersedes:` form)
    "use ```check:``` as the label",
    "`a` and ``rule:`` and ```supersedes:```",
])
def test_validate_accepts_a_field_key_quoted_in_a_code_span_of_any_backtick_length(tmp_path, quoted):
    body = CARD_BODY.replace("rule: the rule\n", f"rule: {quoted}\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0


@pytest.mark.parametrize("fused", [
    "x `applies: mlv-app``",                    # A1: opens with one backtick, closes with two: no span, the key is exposed
    "x ``check: y` z",                          # opens with two, closes with one
    "x ``applies: mlv-app",                     # never closed
    "x `a` applies: mlv-app",                   # after a closed span
    "x `a`b`` applies: mlv-app",
])
def test_validate_refuses_a_field_key_that_no_matching_backtick_run_quotes(tmp_path, capsys, fused):
    body = CARD_BODY.replace("rule: the rule\n", f"rule: {fused}\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


@pytest.mark.parametrize("label", ["Applies  to", "applies\tto", "Applies to", " check ", "RULE", "  Supersedes  "])
def test_validate_refuses_a_bold_label_fused_mid_line_in_any_spelling_the_bus_validator_reads(tmp_path, capsys, label):
    """A2: the bus validator trims the bold label and folds its whitespace, so `- **Applies  to:**` is the field."""
    body = CARD_BODY.replace("rule: the rule\n", f"rule: x - **{label}:** mlv-app\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


def test_validate_names_the_bold_key_in_its_normalised_form(tmp_path, capsys):
    body = CARD_BODY.replace("rule: the rule\n", "rule: x - **Applies  to:** mlv-app\n", 1)
    ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))])
    assert "'applies to:'" in capsys.readouterr().err


@pytest.mark.parametrize("sep", ["\x85", " ", " ", "\x0b", "\x0c", "\x1c", "\x1d", "\x1e"])
def test_validate_does_not_start_a_new_line_at_a_separator_the_bus_validator_does_not_split_on(tmp_path, capsys, sep):
    """A3: str.splitlines() breaks on \\x85 and friends, which made `x<sep>applies: y` look like a line that opens with its own
    field; the bus validator splits on \\n only, so there the key stays inside the rule prose."""
    body = CARD_BODY.replace("rule: the rule\n", f"rule: x{sep}applies: mlv-app\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


# Adversary pass 2 on 5f15cf63 (sol): the exemption is a quoted single-line, space-free TOKEN ending in the key, not a parsed
# markdown span (A1 escaped opener, A2 spans across lines), a bold label is exempt only when it IS a field label (A4), and
# the label whitespace is the JS one, U+FEFF included (A3). Anything the exemption does not recognise is refused: fail closed.

@pytest.mark.parametrize("fused", [
    "x \\` check: fused `",                                  # A1: an escaped opener is not a span
    "x \\`a` check: fused `",
    "use `start\n  end` check: fused `tail\n  close`",       # A2: spans across physical lines expose the text between them
    "use `check:\n  value` as a label",                      # A2: a key in a span that crosses lines is not a quoted token
    "use `a check: b` as a label",                           # a span with spaces is not a quoted token either
    "x - **APPLIES﻿TO:** mlv-app",                      # A3: U+FEFF is whitespace to the bus validator
    "x - **﻿check﻿:** y",
])
def test_validate_refuses_what_the_quoted_token_exemption_does_not_recognise(tmp_path, capsys, fused):
    body = CARD_BODY.replace("rule: the rule\n", f"rule: {fused}\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


@pytest.mark.parametrize("label", ["hooks.check", "x rule", "evidence list rule", "see supersedes"])
def test_validate_scans_a_bold_note_label_that_is_not_a_field_label(tmp_path, capsys, label):
    """A4: `- **hooks.check:** echo ok` is a NOTE to the bus validator (and the card then misses check); only a real field
    label is exempt as the opening of its line."""
    body = CARD_BODY.replace("check: py -3 -m pytest tests/coordination -q\n", f"- **{label}:** echo ok\n")
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


def test_validate_still_accepts_a_bold_note_that_names_no_field_key(tmp_path):
    body = CARD_BODY + "- **Guard:** none yet\n- **Outbox:** outbox:0123456789abcdef mlv-app:0123456789ab\n"
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0


def test_validate_reads_a_crlf_card_as_lf(tmp_path):
    body = CARD_BODY.replace("\n", "\r\n")
    path = tmp_path / "20261009-crlf-card.md"
    path.write_bytes(item_text(target=CARDS, body="@@").encode("utf-8").replace(b"@@", body.encode("utf-8")))
    assert ob.main(["--repo", str(tmp_path), "validate", str(path)]) == 0


def test_validate_leaves_a_field_at_the_start_of_each_line_and_non_card_targets_alone(tmp_path):
    ok = _write_card_item(tmp_path, CARD_BODY, "20261009-ok-card.md")
    trap = tmp_path / "20261009-prose-trap.md"
    trap.write_text(item_text(body="### heading\nthe rule: is prose, and check: too, in a TRAPS entry\n"), encoding="utf-8")
    assert ob.main(["--repo", str(tmp_path), "validate", str(ok), str(trap)]) == 0


def test_validate_accepts_a_bold_bullet_field_at_line_start_and_refuses_one_fused_mid_line(tmp_path, capsys):
    ok = CARD_BODY.replace("check: py -3 -m pytest tests/coordination -q\n", "- **check:** py -3 -m pytest tests/coordination -q\n")
    assert ok != CARD_BODY
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, ok, "20261009-bold-ok.md"))]) == 0
    fused = CARD_BODY.replace("rule: the rule\n", "rule: the rule - **Check:** x\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, fused, "20261009-bold-fused.md"))]) == 1
    err = capsys.readouterr().err
    assert "FIELD_KEY_FUSED" in err and "'check:'" in err and "card line 2" in err


def test_check_commits_lists_an_item_whose_card_has_a_fused_field_key(tmp_path):
    src, base = _range_repo(tmp_path)
    name = "20261009-fused-card.md"
    _commit(src, {f"doctrine-outbox/{name}": item_text(target=CARDS, body=FUSED_CARD_BODY)},
            f"add a fused card\n\nDoctrine-Export: outbox {name}")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    (problems,) = failures.values()
    assert problems[0].startswith(f"DOCTRINE_EXPORT_OUTBOX_ITEM_INVALID: doctrine-outbox/{name}")
    assert "FIELD_KEY_FUSED" in problems[0]


def test_no_committed_outbox_card_has_a_fused_field_key():
    """The corpus guard, no node needed: every tracked card item at HEAD survives the fused-key screen."""
    loaded = [i for i in ob.load_outbox_items(REPO_ROOT, "HEAD") if "item" in i]
    assert loaded
    bad = []
    for entry in loaded:
        try:
            ob.screen_rendered_card(entry["item"])
        except ob.Refusal as e:
            bad.append(f"{entry['path']}: {e}")
    assert not bad, "\n".join(bad)


# ---------- r2: the opening-field exemption IS the bus validator's parseFieldLine (adversary pass on ec096abf: A1 A2 A3 A4) ----------
#
# r1 exempted the opening of a line with a lookalike regex (Python \s and re.IGNORECASE). The bus validator (JavaScript) trims,
# folds and splits differently, so a line it reads as a note was exempt here (`validate` OK, bus refuses) and the reverse. The
# screen now reads a line the way parseFieldLine does (explicit JS whitespace, JS case folding, a value must follow the colon
# after whitespace), and these tests run the vendored JavaScript over the same inputs, so the two cannot drift again.
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M19 give _JS_WS_CHARS Python's \s set (add \x85 and \x1c-\x1f, drop U+FEFF)     -> the whitespace-class test and every A1 parity row
#   M20 fold the bold label with re.IGNORECASE instead of str.lower()                -> the case rows (dotless i, long s, Kelvin)
#   M21 drop the whitespace-or-end requirement after the colon                       -> the A3 rows
#   M22 cap the quoted backtick run at 3                                             -> the A2 run-length rows

_JS_FIELD_SRC = (FIXTURE_DIR / "validate-cards.mjs").as_uri()
_JS_PARSE_ROWS = (f"import {{ readFileSync }} from 'node:fs'; import {{ parseFieldLine }} from '{_JS_FIELD_SRC}';\n"
                  "const rows = JSON.parse(readFileSync(0, 'utf8'));\n"
                  "process.stdout.write(JSON.stringify(rows.map((r) => { const f = parseFieldLine(r); "
                  "return f ? (f.name || (f.note ? '#note' : '#unknown')) : null; })));\n")
_JS_CARD_ERRORS = (f"import {{ readFileSync }} from 'node:fs'; import {{ parseCardsFile }} from '{_JS_FIELD_SRC}';\n"
                   "const texts = JSON.parse(readFileSync(0, 'utf8'));\n"
                   "process.stdout.write(JSON.stringify(texts.map((t) => parseCardsFile(t, 'mlv-app', ['mlv-app']).errors.map((e) => e.reason))));\n")
_JS_CLASSES = ("const all = Array.from({length: 0x10000}, (_, i) => i);\n"
               "process.stdout.write(JSON.stringify({ws: all.filter((i) => /\\s/.test(String.fromCharCode(i))),"
               " trim: all.filter((i) => String.fromCharCode(i).trim() === ''),"
               " lower: Object.fromEntries(all.map((i) => [i, String.fromCharCode(i).toLowerCase()])"
               ".filter(([i, s]) => /^[a-z]+$/.test(s) && s !== String.fromCharCode(i)))}));\n")


def _node(script: str, payload=None):
    result = subprocess.run([shutil.which("node"), "--input-type=module", "-e", script], input=json.dumps(payload or []),
                            capture_output=True, text=True, encoding="utf-8", timeout=180)
    assert result.returncode == 0, result.stderr
    return json.loads(result.stdout)


def _py_row_class(row: str):
    parsed = ob._parse_field_line(row)
    return None if parsed is None else (parsed[1] or ("#note" if parsed[0] == "bold" else "#unknown"))


# every code point JS reads as whitespace, the ones only Python does, and look-alikes neither reads as whitespace
_WS_PROBES = ["\t", "\x0b", "\x0c", " ", "\xa0", "\u1680", "\u2000", "\u2003", "\u200a", "\u202f", "\u205f", "\u3000", "\ufeff",
              "\x85", "\x1c", "\x1d", "\x1e", "\x1f", "\u180e", "\u200b", "\u2060"]
_ROW_TEMPLATES = [
    "- **{w}check:** echo ok", "- **check{w}:** echo ok", "- **Applies{w}to:** mlv-app", "- **applies to{w}:** x",
    "- **check:**{w}echo ok", "- **check:**{w}{w}echo ok", "- **check:**{w}", "- **check:**",
    "check:{w}echo ok", "rule:{w}x", "rule:{w}", "rule:", "{w}check: echo ok", "{w}- **check:** x", "- {w}**check:** x",
    "check{w}: x", "- **check:{w}** x", "- **{w}:** x",
]
# the rows a whole card is built from: the check line only, with a value after it
_E2E_TEMPLATES = ["- **{w}check:** echo ok", "- **check{w}:** echo ok", "- **check:**{w}echo ok", "- **check:**{w}{w}echo ok",
                  "check:{w}echo ok", "{w}check: echo ok", "{w}- **check:** echo ok", "- {w}**check:** echo ok", "check{w}: echo ok"]
_CASE_LABELS = ["check", "CHECK", "Check", "chec\u212a", "chec\u212a ", "mechan\u0131sm", "mechan\u0130sm", "\u017fupersedes", "\u017fUPERSEDES",
                "ev\u0131dence", "Applies To", "applies  TO", "applies\u2003to", "applies\ufeffto", "rul\u0435", "\u0130nfo"]


def _battery_rows() -> list[str]:
    rows = [t.format(w=w) for t in _ROW_TEMPLATES for w in _WS_PROBES]
    rows += [f"- **{lab}:** echo ok" for lab in _CASE_LABELS] + [f"- **{lab}:**echo ok" for lab in _CASE_LABELS]
    rows += [f"{lab}: echo ok" for lab in ["check", "Check", "chec\u212a", "mechan\u0131sm", "\u017fupersedes", "rule", "ru-le", "x"]]
    rows += ["rule:\r", "rule: a\rb", "rule: a\u2028b", "rule: a\u2029b", "- **rule:**\r", "- **rule:** a\u2028b", "- **a\rb:** x", "- **a\nb:** x"]
    rows += ["", " ", "- ", "- **", "- **:** x", "- ****:** x", "- **a*b:** x", "- **a:b:** x", "rule", "rule :", "-rule: x", "- rule: x", "**rule:** x"]
    return rows


@needs_node
def test_the_js_whitespace_class_is_the_javascript_one():
    """A1: the explicit class equals what /\\s/ and String.prototype.trim() read as whitespace, over the whole BMP."""
    js = _node(_JS_CLASSES)
    ours = {ord(c) for c in ob._JS_WS_CHARS}
    assert ours == set(js["ws"]) == set(js["trim"])
    assert 0x85 not in ours and 0x1c not in ours and 0xfeff in ours


@needs_node
def test_ascii_letter_case_folding_is_the_javascript_one():
    """A1: toLowerCase() maps U+212A (Kelvin) to k and nothing else non-ASCII to an ASCII letter; str.lower() agrees, so the label
    fold (not re.IGNORECASE, which also folds the dotless i and the long s) decides what is a field."""
    js = {int(k): v for k, v in _node(_JS_CLASSES)["lower"].items() if not ("A" <= chr(int(k)) <= "Z")}
    py = {c: chr(c).lower() for c in range(0x10000) if re.fullmatch("[a-z]+", chr(c).lower()) and chr(c).lower() != chr(c)
          and not ("A" <= chr(c) <= "Z")}
    assert js == py == {0x212a: "k"}


@needs_node
def test_a_line_is_read_as_a_field_exactly_as_the_bus_validators_parseFieldLine_reads_it():
    rows = _battery_rows()
    js = _node(_JS_PARSE_ROWS, rows)
    assert len(js) == len(rows)
    diffs = [f"{r!r}: js={j} py={_py_row_class(r)}" for r, j in zip(rows, js) if _py_row_class(r) != j]
    assert not diffs, "\n".join(diffs)


def _check_line_card(row: str) -> str:
    assert "check: py -3 -m pytest tests/coordination -q\n" in CARD_BODY
    return CARD_BODY.replace("check: py -3 -m pytest tests/coordination -q\n", f"{row}\n")


@needs_node
def test_validate_and_the_bus_validator_agree_on_every_spelling_of_the_check_line(tmp_path):
    """A1/A3 both ways: a card whose check line is `row` is accepted by validate exactly when the bus validator accepts it, so a
    line the bus reads as a note is refused here and a real field label is never refused. Only rows that carry a literal `check:`
    are compared both ways: the screen judges fused keys, so a row with no literal key (`- **check<U+001C>:** x`, a note to the
    bus, which then misses `check`) is the bus validator's refusal, not this screen's; for those only "bus accepts => validate
    accepts" holds."""
    rows = [t.format(w=w) for t in _E2E_TEMPLATES for w in _WS_PROBES] + [
        f"- **{lab}:** echo ok" for lab in _CASE_LABELS if "chec" in lab.lower()] + [
        "- **Check:** echo ok", "- **CHECK:**\techo ok", "check: echo ok"]
    js = _node(_JS_CARD_ERRORS, [_check_line_card(r) for r in rows])
    bad = []
    for n, (row, errors) in enumerate(zip(rows, js)):
        item = _write_card_item(tmp_path, _check_line_card(row), f"20261009-row{n}.md")
        py_ok = ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 0
        if (not errors and not py_ok) or ("check:" in row and py_ok != (not errors)):
            bad.append(f"{row!r}: bus_ok={not errors} validate_ok={py_ok} {errors[:1]}")
    assert not bad, "\n".join(bad)


@pytest.mark.parametrize("row", [
    "- **\u0085check:** echo ok",          # A1: U+0085 is not JS whitespace: the bus reads a note and misses `check`
    "- **\x1ccheck:** echo ok",
    "- **Check:**echo ok",                  # A3: no whitespace after the colon, the bus reads no field
    "check:echo ok",
    "- **Check:**\x85echo ok",
])
def test_validate_refuses_a_line_the_bus_validator_does_not_read_as_a_field(tmp_path, capsys, row):
    body = CARD_BODY.replace("check: py -3 -m pytest tests/coordination -q\n", f"{row}\ncheck: py -3 -m pytest tests/coordination -q\n")
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


@pytest.mark.parametrize("row", [
    "- **\u017fupersedes:** none",                # long s: re.IGNORECASE folds it to s, toLowerCase does not: a note to the bus
    "- **mechan\u0131sm:** x",                    # dotless i
    "- **check\x1c:** echo ok",                   # U+001C is not JS whitespace: not the check label
    "- **\x1fApplies\x1ato:** mlv-app",
    "- **Check:**",                               # the value may be empty: the bus reads the field (its emptiness is another check)
    "- **\ufeffCheck\u3000:** echo ok",
    "- **Chec\u212a:** echo ok",                  # toLowerCase maps the Kelvin sign to k, so this IS the check field
    "- **CHECK:**\techo ok",
    "- **Check:**\u00a0echo ok",
    "check:\u3000echo ok",
])
def test_validate_does_not_refuse_a_line_the_bus_validator_reads_as_a_field(row):
    # `- **Check:**` alone is an empty field to the bus (a different refusal), so judge only the fused-key screen
    ob.screen_card_field_keys(CARD_BODY.replace("check: py -3 -m pytest tests/coordination -q\n", f"{row}\n"))


@pytest.mark.parametrize("run", ["`", "``", "```", "````", "`````"])
@pytest.mark.parametrize("token", ["check:", "x/check:", "caf\u00e9/check:", "touches/supersedes:"])
def test_validate_accepts_a_field_key_quoted_at_any_equal_length_backtick_run(tmp_path, run, token):
    """A2: a code span closes on a run of the same length, so a 4- or 5-backtick quotation of a key is a quotation."""
    body = CARD_BODY.replace("rule: the rule\n", f"rule: use {run}{token}{run} as the label\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0


@pytest.mark.parametrize("fused", [
    "use ````check:``` as the label",      # opens with four, closes with three
    "use ```check:````` as the label",
    "use ``a b check: c`` as the label",   # a span with spaces in it is no token: refused, fail closed
    "use ````check: ```` as the label",
    "x ``a`` check: v",
])
def test_validate_refuses_a_key_that_an_unequal_backtick_run_does_not_quote(tmp_path, capsys, fused):
    body = CARD_BODY.replace("rule: the rule\n", f"rule: {fused}\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


@pytest.mark.parametrize("label,shown", [
    ("Applies\ufeffto", "applies to"),
    ("Applies\u2003 to", "applies to"),
    ("\u3000APPLIES\u00a0\u00a0TO ", "applies to"),
    ("Chec\u212a", "check"),
    ("  Supersedes  ", "supersedes"),
])
def test_validate_names_a_fused_bold_key_in_the_form_the_bus_validator_reads_it(tmp_path, capsys, label, shown):
    """A4: the diagnostic shows the folded key (JS whitespace folded to one space, lower-cased), not the raw label."""
    body = CARD_BODY.replace("rule: the rule\n", f"rule: x - **{label}:** mlv-app\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert f"'{shown}:'" in capsys.readouterr().err


# Adversary pass r2 on fa3aec80 (sol): A1 the quoted token was masked with SPACES, and a space inside a bold label is label text
# the bus validator trims and folds, so masking `check `rule:`:` made a fabricated `check` label out of a continuation line. The
# mask is a character that is neither whitespace nor a label or key character, so masking never creates or joins a label.

@pytest.mark.parametrize("row", [
    "  - **check `rule:`:** x",                    # A1: the exact attack input: an indented continuation, prose to the bus
    "  - **applies `x/rule:` to:** y",             # the same class through the folded two-word label
    "  - **Where `a/rule:` and `b/check:`:** y",
    "  note `rule:` and `touches/evidence:` quoted",
    "  - **Where:** see `mechanism:` and ``check:`` here",
])
def test_validate_does_not_fabricate_a_field_from_the_mask_of_a_quoted_key(tmp_path, row):
    body = CARD_BODY.replace("rule: the rule\n", f"rule: the rule\n{row}\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0


@needs_node
def test_the_bus_validator_accepts_the_cards_whose_quoted_keys_the_mask_must_leave_alone():
    rows = ["  - **check `rule:`:** x", "  - **applies `x/rule:` to:** y", "  - **Where `a/rule:` and `b/check:`:** y", "  note `rule:` and `touches/evidence:` quoted"]
    cards = [CARD_BODY.replace("rule: the rule\n", f"rule: the rule\n{r}\n", 1) for r in rows]
    assert _node(_JS_CARD_ERRORS, cards) == [[] for _ in rows]


@needs_node
def test_the_bold_label_table_is_the_vendored_bus_validators():
    got = _node(f"import {{ BOLD_LABELS }} from '{_JS_FIELD_SRC}'; process.stdout.write(JSON.stringify(BOLD_LABELS));\n")
    assert ob._BOLD_LABELS == got


# ---------- every committed outbox item must survive the drain's card validation ----------
#
# The drain refuses a card the bus validator rejects (size over 2,000 bytes, an `applies` value that
# is not a fleet member, ...) only AFTER the item has merged, so the lesson silently never ships.
# This renders every tracked doctrine-outbox item at HEAD exactly as drain() does (load_outbox_items
# + render_block) and runs each card through the vendored validator, so CI refuses it before merge.
#
# Named mutation for this block (turns the named test red, then is reverted):
#   M16 skip the validator run in _validator_refusals()   -> test_a_card_the_validator_rejects_is_named_with_its_reason

# The roster `applies` is judged against: the validator's own fleet-membership.mjs run over the bus's
# top-level specs/*.md. A snapshot (CI has no bus clone); a card legitimately naming a newer member
# fails here until this list is refreshed from the bus.
FLEET_MEMBERS_SNAPSHOT = (
    "account-rotation-and-project-continuity", "account-rotation-automation", "adobe-ingester",
    "adversarial-swarms-and-doctrine-publishing-standard", "adversarialllm", "agent-bridge", "airmypc",
    "autonomous-decision-making-with-adversarial-swarms", "autonomous-swarm-adjudication",
    "cli-credential-rotation-automation", "cli-credential-rotation-coexistence",
    "cli-credential-synchronization", "cli-orchestration-standard", "cloudvore", "conjugal",
    "context-ultra-salesforce", "design-loop-protocol", "dispatch-trigger-standard", "dng-auto-processor",
    "doctrine-guard-conflict-prevention", "machine-inventory-schema", "mlv-app",
    "multi-provider-failover-pattern", "parallel-consensus-swarm", "phased-concurrent-review-pattern",
    "posture-templates-conjugal-standard", "pre-rotation-proof-and-resume-dispatcher", "salesforce-tools",
    "spec-adoption-pipeline", "spec-continuous-sync-for-floors",
)


def _validator_refusals(loaded: list[dict], tmp_path: Path) -> list[str]:
    """One line per loaded outbox item the drain would refuse: a parse/name error, or a card the
    vendored validator rejects (judged as title + that card, as the drain's per-card pass does)."""
    bus = tmp_path / "bus"
    (bus / "specs").mkdir(parents=True)
    (bus / "RULINGS.md").write_text("# RULINGS\n", encoding="utf-8")
    for member in FLEET_MEMBERS_SNAPSHOT:
        (bus / "specs" / f"{member}.md").write_text(f"# {member}\n", encoding="utf-8")
    refusals = []
    for it in loaded:
        if "error" in it:
            refusals.append(f"{it['path']}: OUTBOX_ITEM_INVALID: {it['error']}")
            continue
        item = it["item"]
        if item["meta"]["target"] != CARDS:
            continue
        src = it["source_commit"]
        _key, block = ob.render_block(item, "0" * 40 if src == "PENDING" else src)
        cards = tmp_path / f"cards-{it['name']}"
        cards.write_bytes(ob.CARDS_TITLE.encode("utf-8") + block.encode("utf-8"))
        proc = subprocess.run(["node", str(FIXTURE_DIR / "validate-cards.mjs"), "--bus", str(bus),
                               "--file", str(cards), "--project", "mlv-app"],
                              capture_output=True, text=True, encoding="utf-8", timeout=60)
        if proc.returncode != 0:
            reasons = "; ".join(line.split("] ", 1)[-1] for line in proc.stdout.splitlines() if line.startswith("INVALID"))
            refusals.append(f"{it['path']}: validator exit {proc.returncode}: {reasons or (proc.stdout + proc.stderr).strip()}")
    return refusals


@needs_node
def test_every_committed_outbox_item_passes_the_card_validator(tmp_path):
    loaded = ob.load_outbox_items(REPO_ROOT, "HEAD")
    assert loaded, "no doctrine-outbox items at HEAD: the enumeration itself is broken"
    refusals = _validator_refusals(loaded, tmp_path)
    assert not refusals, "the drain would refuse these committed outbox items:\n" + "\n".join(refusals)


@needs_node
def test_a_card_the_validator_rejects_is_named_with_its_reason(tmp_path):
    """The guard test above cannot pass vacuously: an over-size card whose `applies` is not a member
    comes back named, with both validator reasons; an in-limit member card does not."""
    _max_lines, max_bytes = _vendored_card_limits()
    bad_body = _card_with_rendered_bytes(max_bytes + 1).replace(
        "check:", "applies: every board that retires worktrees\ncheck:", 1)
    sha = "a" * 40
    good = {"path": "doctrine-outbox/20261009-good.md", "name": "20261009-good.md", "source_commit": sha,
            "item": ob.parse_item(item_text(target=CARDS, source_commit=sha, body=CARD_BODY))}
    bad = {"path": "doctrine-outbox/20261009-bad.md", "name": "20261009-bad.md", "source_commit": sha,
           "item": ob.parse_item(item_text(target=CARDS, source_commit=sha, body=bad_body))}
    broken = {"path": "doctrine-outbox/Bad Name.md", "name": "Bad Name.md", "error": "ITEM_BAD_FILENAME: Bad Name.md"}
    refusals = _validator_refusals([good, bad, broken], tmp_path)
    assert len(refusals) == 2
    assert refusals[0].startswith("doctrine-outbox/20261009-bad.md: validator exit 1:")
    assert re.search(rf"card is \d+ bytes; the limit is {max_bytes}", refusals[0])
    assert "applies names 'every board that retires worktrees', which is not a fleet member" in refusals[0]
    assert refusals[1] == "doctrine-outbox/Bad Name.md: OUTBOX_ITEM_INVALID: ITEM_BAD_FILENAME: Bad Name.md"


# ---------- drain: the sent-ledger read is typed and fail-closed (OUTBOX-SENT-GUARD-LEDGER-READ-HARDENING-1 r2) ----------

@pytest.mark.parametrize("content, code", [
    (b"\xff\n", "sent-ledger-unreadable"),                                    # not UTF-8: used to be a traceback
    (b'{"key": "0123456789abcdef"}\n{bad\n', "sent-ledger-partial"),          # a corrupt row was silently dropped
    (b'{"key": ""}\n', "sent-ledger-partial"),                                # an empty key was accepted as a key
])
def test_drain_on_an_unreadable_or_corrupt_ledger_is_a_typed_unknown_and_publishes_nothing(tmp_path, capsys, content, code):
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"
    ledger.write_bytes(content)
    before = git(bare, "rev-parse", "master")

    rc = ob.main(["--repo", str(src), "drain", "--bus", str(clone), "--ref", "HEAD", "--ledger", str(ledger), "--push"])

    err = capsys.readouterr().err
    assert rc == 2
    assert f"[doctrine-outbox] UNKNOWN {code}" in err and "Traceback" not in err, err
    assert git(bare, "rev-parse", "master") == before
    assert ledger.read_bytes() == content


def test_drain_kernel_filing_shares_the_strict_ledger_read(tmp_path):
    bare, clone = init_bus(tmp_path)
    src = init_source(tmp_path)
    add_item(src, "20260925-example.md")
    ledger = tmp_path / "sent.jsonl"
    ledger.write_bytes(b"\xff\n")
    with pytest.raises(ob.Unknown) as excinfo:
        ob.drain_kernel_filing(src, clone, "HEAD", ledger, [], push=False)
    assert excinfo.value.code == "sent-ledger-unreadable"


# ---------- the card heading is the whole LF-delimited first line, read as the bus validator reads it (r3 B1) ----------
#
# Sol r2 B1: parse_item read the heading with str.splitlines()[0] and rstrip(), and screen_card_field_keys skipped its whole first
# LF row, so `## mlv-app/example-card<U+0085>check: x` passed both: the heading was only the prefix before the separator and the
# fused key rode in the skipped row. The bus splits on "\n" only and trims with JS trim(), so it reads that whole row as the heading
# and rejects it. The heading row is now judged exactly as the bus judges it.
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M23 read the heading with splitlines()[0].rstrip() again   -> the separator rows and the trailing-whitespace parity rows

_HEADING_SEPARATORS = ["\x85", "\x0b", "\x0c", "\x1c", "\u2028", "\u2029"]


def _heading_fused_card(sep: str, key: str) -> str:
    return CARD_BODY.replace("## mlv-app/example-card\n", f"## mlv-app/example-card{sep}{key}: fused-heading-key\n", 1)


@pytest.mark.parametrize("sep", _HEADING_SEPARATORS)
@pytest.mark.parametrize("key", ob.CARD_FIELDS)
def test_validate_refuses_a_field_key_fused_into_the_heading_row_after_a_non_lf_separator(tmp_path, capsys, sep, key):
    body = _heading_fused_card(sep, key)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "ITEM_BODY_NOT_A_CARD" in capsys.readouterr().err


@needs_node
def test_every_heading_row_the_bus_rejects_is_refused_and_every_one_it_accepts_is_accepted(tmp_path):
    """The bus is the oracle: a heading row that carries a separator, trailing whitespace or a leading oddity is judged by the
    vendored parseCardsFile and by validate on the same card, and the two agree."""
    heads = ["## mlv-app/example-card" + s + t for s in _HEADING_SEPARATORS + _WS_PROBES + [""] for t in ("", "check: x")]
    heads += [w + "## mlv-app/example-card" for w in _WS_PROBES]
    # the bus reads the heading as text.slice(3).trim(): whitespace after `## ` and around the id is trimmed, not refused (adversary r3 A1)
    heads += ["## " + w + "mlv-app/example-card" for w in _WS_PROBES] + ["##  mlv-app/example-card", "## \tmlv-app/example-card  ",
                                                                         "##\tmlv-app/example-card", "## mlv-app/example-card",
                                                                         "## mlv-app /example-card", "## mlv-app/ example-card"]
    cards = [CARD_BODY.replace("## mlv-app/example-card", h, 1) for h in heads]
    js = _node(_JS_CARD_ERRORS, cards)
    bad = []
    for n, (head, card, errors) in enumerate(zip(heads, cards, js)):
        item = _write_card_item(tmp_path, card, f"20261009-head{n}.md")
        py_ok = ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 0
        if py_ok != (not errors):
            bad.append(f"{head!r}: bus_ok={not errors} validate_ok={py_ok} {errors[:1]}")
    assert not bad, "\n".join(bad)


# ---------- r4: a lone CR is not a line break, and a huge input reaches its cap in linear time (Sol r3 B1 B2) ----------
#
# B1: the text readers turned a lone CR into LF, so `rule: x<CR>check: hidden` (ONE row to the bus: a fused key) became two
# accepted fields; validate said OK and the drain rendered a duplicate `check` the bus rejects. The readers now keep a lone CR and
# parse_item refuses it in a card (ITEM_CARD_LONE_CR). B2: the bold-line regex backtracked quadratically on a long whitespace run
# that ends in a line separator, `_card_rows` removed leading blank rows one pop(0) at a time, and the field-key screen ran
# before the byte cap, so an oversized input paid the quadratic cost before it was refused.
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M19 read items with read_text / a text-mode git pipe again             -> every lone-CR test
#   M20 restore the `{WS}+{NOT_EOL}*\Z` bold-line regex or the pop(0) loop -> the pre-cap timing tests

def _lone_cr_body(key: str) -> str:
    body = CARD_BODY.replace("rule: the rule\n", f"rule: x\r{key}: hidden\n", 1)
    assert "\r" in body and body != CARD_BODY
    return body


@pytest.mark.parametrize("key", ob.CARD_FIELDS)
def test_validate_refuses_a_card_whose_lone_cr_would_otherwise_hide_a_fused_field_key(tmp_path, capsys, key):
    item = tmp_path / "20261009-lone-cr.md"
    item.write_bytes(item_text(target=CARDS, body=_lone_cr_body(key)).encode("utf-8"))   # LF line ends, one lone CR, no translation
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 1
    assert "ITEM_CARD_LONE_CR" in capsys.readouterr().err


@pytest.mark.parametrize("key", ob.CARD_FIELDS)
def test_check_commits_lists_a_card_whose_lone_cr_would_otherwise_hide_a_fused_field_key(tmp_path, key):
    src, base = _range_repo(tmp_path)
    name = "20261009-lone-cr-card.md"
    sha = _commit(src, {f"doctrine-outbox/{name}": item_text(target=CARDS, body=_lone_cr_body(key))},
                  f"add a lone-CR card\n\nDoctrine-Export: outbox {name}")
    failures = ob.check_commits(src, f"{base}..HEAD", [])
    problems = [p for ps in failures.values() for p in ps]
    assert problems and all("ITEM_CARD_LONE_CR" in p for p in problems)
    # the `trailer_mode: bare` reader (check_commit_bare) reads the same blob through the same item reader
    bare = ob.check_commit_bare(src, sha, [])
    assert [p for p in bare if "ITEM_CARD_LONE_CR" in p], bare


def test_the_drain_reader_refuses_a_card_with_a_lone_cr_and_keeps_an_entrys_old_reading(tmp_path):
    src, _base = _range_repo(tmp_path)
    _commit(src, {"doctrine-outbox/20261009-lone-cr-card.md": item_text(target=CARDS, body=_lone_cr_body("check")),
                  "doctrine-outbox/20261009-lone-cr-entry.md": item_text(body="### Entry\nline one\rline two\n")},
            "add a card and an entry that carry a lone CR")
    by_name = {e["name"]: e for e in ob.load_outbox_items(src, "HEAD")}
    assert "ITEM_CARD_LONE_CR" in by_name["20261009-lone-cr-card.md"]["error"]
    assert by_name["20261009-lone-cr-entry.md"]["item"]["body"] == "### Entry\nline one\nline two\n"   # an entry: CR read as LF, as before


def test_a_card_with_crlf_line_ends_is_still_accepted(tmp_path):
    item = tmp_path / "20261009-crlf-card.md"
    item.write_bytes(item_text(target=CARDS, body=CARD_BODY).replace("\n", "\r\n").encode("utf-8"))
    assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 0


_PRE_CAP_BUDGET_S = 3.0


def _timed(fn):
    t0 = time.perf_counter()
    result = fn()
    return result, time.perf_counter() - t0


@pytest.mark.parametrize("sep", [" ", " ", "\n", "\r"])
def test_a_long_whitespace_run_ending_in_a_line_separator_is_parsed_in_linear_time(sep):
    row = "- **check:**" + " " * 60000 + "y" + sep + "z"
    _, took = _timed(lambda: ob._parse_field_line(row))
    assert took < _PRE_CAP_BUDGET_S, f"{took:.2f}s for 60000 spaces: the bold-line match is not linear"


def test_the_bold_line_reading_is_unchanged_by_the_linear_tail_check():
    """The linear tail check agrees with the regex it replaced (`\\s+.*` to the end, JavaScript's classes) on a table of tails."""
    old = re.compile(rf"- \*\*[^*:]+:\*\*(?:{ob._JS_WS}+{ob._JS_NOT_EOL}*)?\Z")
    tails = ["", " ", " x", " z", " \n z", "x", " ", "  \r  y  z", " y\nz", " y ", "  \t", "  q",
             "﻿a", "\x85a", " a  ", "\n\n\n", "     b", "b "]
    for tail in tails:
        row = "- **check:**" + tail
        parsed = ob._parse_field_line(row)
        assert (parsed is not None and parsed[0] == "bold") == bool(old.match(row)), repr(tail)


def test_a_body_of_many_leading_blank_rows_is_split_in_linear_time():
    body = "\n" * 400000 + CARD_BODY
    rows, took = _timed(lambda: ob._card_rows(body))
    assert rows[0] == "## mlv-app/example-card"
    assert took < _PRE_CAP_BUDGET_S, f"{took:.2f}s for 400000 blank rows"


def test_an_oversized_card_is_refused_at_the_cap_before_the_field_key_screen_reads_it(monkeypatch):
    called = []
    monkeypatch.setattr(ob, "screen_card_field_keys", lambda body: called.append(len(body)))
    huge = CARD_BODY.replace("mechanism: the mechanism\n", "mechanism: " + "m" * 50000 + "\n", 1)
    item = {"meta": {"target": CARDS, "kind": "trap", "source_commit": "PENDING"}, "body": huge}
    with pytest.raises(ob.Refusal) as e:
        ob.screen_rendered_card(item)
    assert e.value.code == "CARD_INVALID"
    assert not called, "the field-key screen ran on an input over the byte cap"


@pytest.mark.parametrize("sep", [" ", " "])
def test_validate_refuses_a_million_space_bold_row_at_the_cap_in_bounded_time(tmp_path, capsys, sep):
    body = CARD_BODY.replace("check: py -3 -m pytest tests/coordination -q\n", "- **check:**" + " " * 1000000 + "y" + sep + "z\n", 1)
    item = _write_card_item(tmp_path, body)
    rc, took = _timed(lambda: ob.main(["--repo", str(tmp_path), "validate", str(item)]))
    assert rc == 1 and "CARD_INVALID" in capsys.readouterr().err
    assert took < 10, f"{took:.1f}s to refuse a 1 MB card"


# ---------- r4 fix 1: adversary pass on 1e217283 (A1 a margin strip ate a trailing CR, A2 strict file decode, A3 limits before Law 4) ----------

def test_a_committed_card_that_ends_in_a_lone_cr_is_refused_by_every_committed_item_reader(tmp_path):
    src, base = _range_repo(tmp_path)
    name = "20261009-trailing-cr.md"
    sha = _commit(src, {f"doctrine-outbox/{name}": item_text(target=CARDS, body=CARD_BODY + "\r")},
                  f"add a card that ends in a lone CR\n\nDoctrine-Export: outbox {name}")
    problems = [p for ps in ob.check_commits(src, f"{base}..HEAD", []).values() for p in ps]
    assert problems and all("ITEM_CARD_LONE_CR" in p for p in problems), problems
    assert [p for p in ob.check_commit_bare(src, sha, []) if "ITEM_CARD_LONE_CR" in p]
    (entry,) = [e for e in ob.load_outbox_items(src, "HEAD") if e["name"] == name]
    assert "ITEM_CARD_LONE_CR" in entry["error"]
    assert ob._item_key(src, "HEAD", f"doctrine-outbox/{name}") is None


def test_the_readers_translate_a_lone_cr_as_they_always_did_and_report_it_separately():
    assert ob.item_text_from_bytes(b"a\rb\r\nc\r") == "a\nb\nc\n"
    assert ob.has_lone_cr(b"a\rb") and ob.has_lone_cr(b"x\r") and ob.has_lone_cr(b"\r\r\n")
    assert not ob.has_lone_cr(b"a\r\nb\n")


def test_a_non_card_item_with_cr_line_ends_reads_exactly_as_before(tmp_path):
    """Adversary pass on 14c63ace A1 A2: keeping a lone CR in every item changed how an entry parsed (a CR-only file lost its front
    matter; a trailing CR doubled the final LF and moved the idempotency key). Only a card refuses a lone CR now."""
    cr_only = tmp_path / "20261112-cr-entry.md"
    cr_only.write_bytes(b"---\rtarget: RECEIPTS.md\rkind: receipt\rsource_commit: PENDING\rlaw4: attested\r---\r### Entry\rBody\r")
    assert ob.main(["--repo", str(tmp_path), "validate", str(cr_only)]) == 0
    (tmp_path / "r").mkdir()
    src, _base = _range_repo(tmp_path / "r")
    lf = item_text(target="RECEIPTS.md", kind="receipt", body="### Entry\nBody\n")
    _commit(src, {"doctrine-outbox/20261112-lf-receipt.md": lf, "doctrine-outbox/20261112-cr-receipt.md": lf.rstrip("\n") + "\r"},
            "add a receipt with and without a trailing CR")
    by_name = {e["name"]: e for e in ob.load_outbox_items(src, "HEAD")}
    assert by_name["20261112-cr-receipt.md"]["item"]["body"] == by_name["20261112-lf-receipt.md"]["item"]["body"] == "### Entry\nBody\n"
    assert (ob._item_key(src, "HEAD", "doctrine-outbox/20261112-cr-receipt.md")[1]
            == ob._item_key(src, "HEAD", "doctrine-outbox/20261112-lf-receipt.md")[1])


def test_a_file_read_decodes_strictly_and_a_git_blob_read_replaces_as_each_did_before():
    with pytest.raises(UnicodeDecodeError):
        ob.item_text_from_bytes(b"a\xffb", errors="strict")
    assert ob.item_text_from_bytes(b"a\xffb") == "a�b"


def test_validate_refuses_a_128000_character_word_at_the_cap_before_the_law4_email_scan(tmp_path, capsys):
    body = CARD_BODY.replace("rule: the rule\n", "rule: " + "x" * 128000 + "\n", 1)
    item = _write_card_item(tmp_path, body)
    rc, took = _timed(lambda: ob.main(["--repo", str(tmp_path), "validate", str(item)]))
    assert rc == 1 and "CARD_INVALID" in capsys.readouterr().err
    assert took < _PRE_CAP_BUDGET_S, f"{took:.1f}s to refuse a 128 KB word: Law 4 scanned it before the cap"


def test_check_commits_refuses_a_128000_character_word_at_the_cap_before_the_law4_email_scan(tmp_path):
    src, base = _range_repo(tmp_path)
    name = "20261009-long-word.md"
    _commit(src, {f"doctrine-outbox/{name}": item_text(target=CARDS, body=CARD_BODY.replace("rule: the rule\n", "rule: " + "x" * 128000 + "\n", 1))},
            f"add a card with a long word\n\nDoctrine-Export: outbox {name}")
    failures, took = _timed(lambda: ob.check_commits(src, f"{base}..HEAD", []))
    assert [p for ps in failures.values() for p in ps if "CARD_INVALID" in p]
    assert took < _PRE_CAP_BUDGET_S, f"{took:.1f}s"


# ---------- r5: a whitespace-only row before the heading is skipped as the bus skips it (adversary pass on 36e4753f A1) ----------
#
# A1: a standalone U+0085 (or U+001C..U+001F) row between the front matter and the heading is accepted by the base (Python's
# str.lstrip() eats it) and by the bus (parseCardsFile ignores any non-card-like row before the first card), but r3's row split
# kept it and card_heading_row took it as the heading: ITEM_BODY_NOT_A_CARD. A row is blank, to be skipped, when EITHER Python's
# strip() or JavaScript's trim() empties it (one rule, _is_blank_row, shared by every site that reads the card's rows).
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M24 skip only the rows JS trim() empties again (the 36e4753f rule) -> every U+0085 / U+001C..U+001F row below

# standalone rows: first those Python's strip() empties and JavaScript's trim() does not (A1), then rows both empty, then JS-only
_PREAMBLE_ROWS = ["\x85", "\x1c", "\x1d", "\x1e", "\x1f", "\x85\x85", " \x85 ", "\x1c\x1d\x1e\x1f", "\t\x85", "\x85\ufeff", "\ufeff", "\ufeff\x1c",
                  "\u2003", "\xa0", " ", "\x0b", "\u2028"]


def _preamble_card(row: str) -> str:
    return row + "\n" + CARD_BODY


@needs_node
def test_a_whitespace_only_preamble_row_is_judged_as_the_bus_judges_it(tmp_path):
    cards = [_preamble_card(r) for r in _PREAMBLE_ROWS]
    js = _node(_JS_CARD_ERRORS, cards)
    assert all(not errors for errors in js), "the bus no longer ignores one of these rows; the table is stale"
    bad = []
    for n, (row, card) in enumerate(zip(_PREAMBLE_ROWS, cards)):
        item = _write_card_item(tmp_path, card, f"20261112-pre{n}.md")
        if ob.main(["--repo", str(tmp_path), "validate", str(item)]) != 0:
            bad.append(repr(row))
    assert not bad, f"the bus accepts these and validate refuses them: {bad}"


@needs_node
def test_validate_never_accepts_a_preamble_row_the_bus_would_read_as_a_card_field(tmp_path):
    rows = ["check: echo ok", "- **check:** x", "### Entry", "\x85check: x", "\ufeff### Entry"]
    cards = [_preamble_card(r) for r in rows]
    js = _node(_JS_CARD_ERRORS, cards)
    for n, (row, card, errors) in enumerate(zip(rows, cards, js)):
        item = _write_card_item(tmp_path, card, f"20261112-bad{n}.md")
        if ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 0:
            assert not errors, f"validate accepted {row!r}, which the bus rejects: {errors[:1]}"


@pytest.mark.parametrize("row", ["\x85", "\x1c", "\x1d", "\x1e", "\x1f"])
def test_every_reader_accepts_a_standalone_python_only_whitespace_row_before_the_heading(tmp_path, capsys, row):
    body = _preamble_card(row)
    # validate (the working-tree reader)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0, capsys.readouterr().err
    # the committed-blob readers: check_commits, check_commit_bare, load_outbox_items, _item_key
    (tmp_path / "r").mkdir()
    src, base = _range_repo(tmp_path / "r")
    name = "20261112-preamble-card.md"
    sha = _commit(src, {f"doctrine-outbox/{name}": item_text(target=CARDS, body=body)},
                  f"add a card with a {row!r} preamble row\n\nDoctrine-Export: outbox {name}")
    assert not [p for ps in ob.check_commits(src, f"{base}..HEAD", []).values() for p in ps]
    # the bare reader also judges the trailer form (`outbox <name>` is not a bare-mode value); only the card's own verdict is asked here
    assert [p for p in ob.check_commit_bare(src, sha, []) if "ITEM_" in p or "CARD" in p or "FIELD_KEY" in p] == []
    (entry,) = [e for e in ob.load_outbox_items(src, "HEAD") if e["name"] == name]
    assert "item" in entry, entry
    keyed = ob._item_key(src, "HEAD", f"doctrine-outbox/{name}")
    assert keyed is not None
    item, key = keyed
    assert key == ob.idempotency_key(ob.added_in(src, "HEAD", f"doctrine-outbox/{name}"), CARDS, item["body"])


def test_card_heading_row_and_card_rows_share_one_blank_row_rule():
    for row in ["\x85", "\x1c", "\ufeff", "\x85\ufeff", " \t"]:
        body = row + "\n" + CARD_BODY
        assert ob.card_heading_row(body) == "## mlv-app/example-card", repr(row)
        assert ob._card_rows(body)[0] == "## mlv-app/example-card", repr(row)
        assert ob._is_blank_row(row), repr(row)
    assert not ob._is_blank_row("x") and not ob._is_blank_row("\u200b") and not ob._is_blank_row("\x85x")


def test_a_non_whitespace_preamble_row_is_still_refused(tmp_path, capsys):
    for n, row in enumerate(["\u200b", "\u2060", "\u180e", "note"]):
        item = _write_card_item(tmp_path, _preamble_card(row), f"20261112-junk{n}.md")
        assert ob.main(["--repo", str(tmp_path), "validate", str(item)]) == 1, repr(row)
        assert "ITEM_BODY_NOT_A_CARD" in capsys.readouterr().err


# ---------- r5 fix 1: adversary pass on cd5b0b6c (A1 a kept preamble breaks the append, A2 item_heading read the preamble) ----------
#
# A1: a whitespace-only preamble row was accepted but kept in the rendered block, so appended after an existing card it was a body
# row of that card (`\ufeff\x85` is a continuation with no field above it). The rendered card now starts at its heading.
# A2: item_heading read the first line of body.lstrip(), which keeps U+FEFF, so a published_as claim was verified against U+FEFF
# and a sent-item supersede named it, not the card id. A card's heading is card_heading_row for every consumer.
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M25 render a card with its preamble rows again / read item_heading as body.lstrip().splitlines()[0] -> the tests below

_PRIOR_CARD = ("## mlv-app/prior\nrule: the rule\nmechanism: the mechanism\ncheck: git status\nsupersedes: none\nevidence: measured\n")
_APPEND_PREAMBLES = ["\ufeff\x85", "\x85\ufeff", "\x85", "\ufeff", "\x1c", " \x85 ", "\u2003\x1d", "\x85\x85\x85"]


@needs_node
def test_a_card_with_a_preamble_row_renders_a_block_that_appends_cleanly_after_an_existing_card():
    items = [{"meta": {"target": CARDS, "kind": "trap", "source_commit": "PENDING"}, "body": _preamble_card(r)} for r in _APPEND_PREAMBLES]
    files = [_PRIOR_CARD + "\n" + ob.render_block(item, "0" * 40)[1] for item in items]
    bad = [f"{r!r}: {e[:1]}" for r, e in zip(_APPEND_PREAMBLES, _node(_JS_CARD_ERRORS, files)) if e]
    assert not bad, "\n".join(bad)


def test_the_idempotency_key_still_covers_the_authored_body_preamble_and_all():
    body = _preamble_card("\x85")
    item = {"meta": {"target": CARDS, "kind": "trap", "source_commit": "PENDING"}, "body": body}
    key, block = ob.render_block(item, "0" * 40)
    assert key == ob.idempotency_key("0" * 40, CARDS, body)
    assert block.startswith("## mlv-app/example-card\n") and "\x85" not in block


@pytest.mark.parametrize("row", _APPEND_PREAMBLES)
def test_item_heading_of_a_card_is_its_heading_not_its_preamble(row):
    item = {"meta": {"target": CARDS, "kind": "trap", "source_commit": "PENDING"}, "body": _preamble_card(row)}
    assert ob.item_heading(item) == "## mlv-app/example-card"


def test_item_heading_of_an_entry_reads_as_before():
    item = {"meta": {"target": "TRAPS.md", "kind": "trap", "source_commit": "PENDING"}, "body": "  \n### An entry  \nBody\n"}
    assert ob.item_heading(item) == "### An entry"


@pytest.mark.parametrize("row", ["\ufeff", "\ufeff\x85", "\x85"])
def test_a_published_as_claim_is_verified_against_the_cards_heading_not_its_preamble(monkeypatch, row):
    sha = "1" * 40
    item = {"meta": {"target": CARDS, "kind": "trap", "source_commit": "PENDING", "published_as": sha},
            "body": row + "\n## mlv-app/never-published\nrule: the rule\n"}
    monkeypatch.setattr(ob, "git_try", lambda *a, **k: (0, "", ""))
    monkeypatch.setattr(ob, "bus_file_at", lambda *a, **k: "\ufeff\n## mlv-app/unrelated-card\nrule: the rule\n")
    why = ob.verify_published_as(Path("."), "2" * 40, item)
    assert why and "never-published" in why, why
    monkeypatch.setattr(ob, "bus_file_at", lambda *a, **k: "## mlv-app/never-published\nrule: the rule\n")
    assert ob.verify_published_as(Path("."), "2" * 40, item) is None


# ---------- r5 fix 2: adversary pass on b68df2a5 (A1 a closing backtick re-used as the opener of a quotation) ----------
#
# A1: in `x `!`check:` git status` the span `!` is closed, so `check:` is bare text with a fused key; the quotation pattern took the
# CLOSING backtick after `!` as an opener and masked `check:`, so the card passed validate and failed the bus (missing field 'check').
# A backtick run quotes only when it OPENS: an even number of runs before it in the row (runs pair up left to right).
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M26 mask every quotation-shaped token again, whatever precedes it -> every row below

@pytest.mark.parametrize("n", [1, 2, 3])
@pytest.mark.parametrize("punct", ["!", ",", ".", ";", "(", ")", "-", "x"])
@pytest.mark.parametrize("key", ob.CARD_FIELDS)
def test_validate_refuses_a_key_after_a_closed_span_whose_closing_run_would_open_a_fake_quotation(tmp_path, capsys, n, punct, key):
    run = "`" * n
    body = CARD_BODY.replace("rule: the rule\n", f"rule: x {run}{punct}{run}{key}:{run} git status\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


def test_a_quotation_after_a_closed_span_is_still_a_quotation(tmp_path):
    body = CARD_BODY.replace("rule: the rule\n", "rule: a `b` then `check:` and ``rule:`` and `c` then ```supersedes:``` ok\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0


# ---------- r6 fix 1: Sol r5 B1 (an escaped backtick run counted as a delimiter masked a bare fused key) ----------
#
# B1: in `x \`a`!`check:` git status` the first run is escaped (text), so `a` is a span, `!` is text and `check:` follows a CLOSED span.
# The parity count took the escaped run as a delimiter, read an even count and masked `check:`: validate and both commit-check modes
# accepted a card the bus rejects (missing field 'check'). A run preceded by an odd number of backslashes is not counted and a token
# after one is not masked (fail closed); an even number is an escaped backslash and the run stays real.
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M27 count every backtick run again, whatever precedes it -> the odd-backslash rows below

@pytest.mark.parametrize("slashes", ["\\", "\\\\\\"])
@pytest.mark.parametrize("punct", ["!", ",", "("])
@pytest.mark.parametrize("key", ob.CARD_FIELDS)
def test_validate_refuses_a_key_after_an_escaped_backtick_run_the_parity_must_not_count(tmp_path, capsys, slashes, punct, key):
    body = CARD_BODY.replace("rule: the rule\n", f"rule: x {slashes}`a`{punct}`{key}:` git status\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


@pytest.mark.parametrize("key", ob.CARD_FIELDS)
def test_the_screen_refuses_the_escaped_run_row_on_the_shared_entry_every_reader_calls(key):
    with pytest.raises(ob.Refusal) as e:
        ob.screen_card_field_keys(CARD_BODY.replace("rule: the rule\n", f"rule: x \`a`!`{key}:` git status\n", 1))
    assert e.value.code == "FIELD_KEY_FUSED"


@pytest.mark.parametrize("slashes", ["\\\\", "\\\\\\\\"])
def test_an_even_backslash_prefix_leaves_the_run_real_so_the_later_quotation_still_quotes(tmp_path, slashes):
    body = CARD_BODY.replace("rule: the rule\n", f"rule: x {slashes}`a`!`check:` git status\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0


def test_an_escaped_run_after_the_quotation_does_not_unquote_it(tmp_path):
    body = CARD_BODY.replace("rule: the rule\n", "rule: x `check:` then \`a` ok\n", 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0


# ---------- r6 fix 2: adversary pass on 0a19848c (A1 a lone shorter run between equal runs, A2 a span that crosses rows) ----------
#
# A1: in ``a`!``check:`` the lone run is skipped by the first pair (a code span closes only on an EQUAL run), so the next double run
# is a CLOSER and `check:` is bare. Counting runs read it as an opener. A2: `x `a` then, on the next row, `!`check:` is one span
# across the two rows: the row's own count restarted at zero and masked `check:`. A token is masked only when the CommonMark pairing
# of the row's runs makes its opening run an opener; a run with no partner in the row (or an escaped one) stops masking from there
# on, in this row and every later one.
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M28 count runs again (even/odd) and restart the count on every row -> every row below

@pytest.mark.parametrize("key", ob.CARD_FIELDS)
@pytest.mark.parametrize("rows", [
    "rule: x ``a`!``{key}:`` git status\n",                       # A1: a 1-run skipped between a 2-run pair
    "rule: x ```a``!```{key}:``` git status\n",                   # a 2-run skipped between a 3-run pair
    "rule: x `a\n  !`{key}:` git status\n",                       # A2: the span crosses to the next row
    "rule: x ``a\n  `!``{key}:`` git status\n",                   # A2 with an unequal run in between
    "rule: x `a\n  and more\n  !`{key}:` git status\n",           # A2 across two rows
    "rule: x ``a\ncheck: y `z`\n  !``{key}:`` git status\n",      # a later row after an unpaired run, whatever it holds
])
def test_validate_refuses_a_key_after_runs_that_pair_the_other_way_or_across_rows(tmp_path, capsys, rows, key):
    body = CARD_BODY.replace("rule: the rule\n", rows.replace("{key}", key), 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


@pytest.mark.parametrize("row", [
    "rule: ``a`b`` then ``check:`` ok\n",                         # a pair that contains a lone run, then a real quotation
    "rule: `a` `check:` ``b`c`` `rule:` ok\n",
    "rule: x ``a`!``y then `check:` ok\n",
])
def test_a_quotation_after_pairs_that_close_in_the_row_is_still_a_quotation(tmp_path, row):
    body = CARD_BODY.replace("rule: the rule\n", row, 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0


@pytest.mark.parametrize("key", ob.CARD_FIELDS)
def test_the_screen_refuses_the_crossing_and_skipped_run_rows_on_the_entry_every_reader_calls(key):
    for rows in (f"rule: x ``a`!``{key}:`` git status\n", f"rule: x `a\n  !`{key}:` git status\n"):
        with pytest.raises(ob.Refusal) as e:
            ob.screen_card_field_keys(CARD_BODY.replace("rule: the rule\n", rows, 1))
        assert e.value.code == "FIELD_KEY_FUSED"


def test_the_run_pairing_is_linear_in_the_number_of_runs(tmp_path):
    row = "rule: " + " ".join("`" * (1 + k % 40) for k in range(1500)) + " x\n"
    t = time.monotonic()
    ob._mask_quotations(row.rstrip("\n"))
    assert time.monotonic() - t < 1.0


# ---------- r6 fix 3: adversary pass on 4640f9b8 (A1 a backtick that markup reads as text, not as a code-span delimiter) ----------
#
# A1: in `<i title="`">a`!`check:` git status` the backtick inside the HTML attribute is text, so `a`!` is a span and `check:` is bare;
# the pairing counted the attribute backtick as a delimiter, shifted every pairing after it and masked `check:`. Raw HTML, comments,
# autolinks, link destinations and titles, and reference definitions all read a backtick as text, so the first of them stops masking
# (a later row too, as a tag can cross rows). A quotation BEFORE the markup is still a quotation.
#
# Named mutation for this block (turns the named tests red, then is reverted):
#   M29 drop the `<` and `]` events from _INLINE_EVENT_RE -> every refusal row below

@pytest.mark.parametrize("key", ob.CARD_FIELDS)
@pytest.mark.parametrize("rows", [
    'rule: <i title="`">a`!`{key}:` git status\n',                # the attack: a backtick inside an HTML attribute
    "rule: <!-- ` -->a`!`{key}:` git status\n",                   # an HTML comment
    "rule: <http://a`b>a`!`{key}:` git status\n",                 # an autolink
    "rule: [t](http://a`b) a`!`{key}:` git status\n",             # a link destination
    'rule: [t](u "`") a`!`{key}:` git status\n',                  # a link title
    "rule: [t]: http://a`b a`!`{key}:` git status\n",             # a reference definition
    'rule: <i title="`"\n  >a`!`{key}:` git status\n',            # a tag that crosses rows
])
def test_validate_refuses_a_key_after_markup_that_reads_a_backtick_as_text(tmp_path, capsys, rows, key):
    body = CARD_BODY.replace("rule: the rule\n", rows.replace("{key}", key), 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 1
    assert "FIELD_KEY_FUSED" in capsys.readouterr().err


@pytest.mark.parametrize("key", ob.CARD_FIELDS)
def test_the_screen_refuses_the_markup_row_on_the_entry_every_reader_calls(key):
    with pytest.raises(ob.Refusal) as e:
        ob.screen_card_field_keys(CARD_BODY.replace("rule: the rule\n", f'rule: <i title="`">a`!`{key}:` git status\n', 1))
    assert e.value.code == "FIELD_KEY_FUSED"


def test_a_quotation_before_the_markup_is_still_a_quotation(tmp_path):
    body = CARD_BODY.replace("rule: the rule\n", 'rule: use `check:` then <i title="x">y</i> and [t](u)\n', 1)
    assert ob.main(["--repo", str(tmp_path), "validate", str(_write_card_item(tmp_path, body))]) == 0


# ---------- DOCTRINE-OUTBOX-MARKUP-CLASS-COMPLETENESS-1: one table over every CommonMark inline class ----------
#
# #801 r1-r6 found the markup classes one at a time (unequal runs, escaped runs, spans across rows, a closing run reused as an
# opener, backticks inside raw HTML / autolinks / link destinations / reference definitions): each adversary pass named the next
# class the per-class code had not modelled. This table is the completeness guard: every CommonMark inline construct (code spans
# of any backtick length, backslash escapes, character references, raw HTML of all five kinds, autolinks, inline links and images,
# reference links, emphasis, hard breaks) against the one thing the screen decides -- whether a backtick-quoted field key is a real
# code span (so it is a quotation) or text (so the key is fused). The verdict is the SCREEN's: REFUSED where the key is bare or
# the row cannot be classified (fail closed: the author rewords), ACCEPTED only where the row's code spans are exactly CommonMark's.
# The tail `a`!`KEY:` git status` is the probe: if an earlier construct made one of its three backtick runs text, the runs pair
# the other way and `KEY:` is bare (CommonMark: the `!` span is closed, `KEY:` is text); a screen that took the construct for
# plain text would mask `KEY:` and pass a card the bus rejects. Source column: the #801 round that found the class, or the
# CommonMark rule the row exercises. Expected verdicts are hand-derived from CommonMark 0.31.2 (no renderer is a dependency).
#
# Named mutation for this block (turns the named rows red, then is reverted):
#   M30 stop only at `<` and `](` / `]:` again (the per-class stop set) -> the reference-link and in-span rows

_TAIL = "a`!`@K@:` git status"
_MARKUP_CLASS_TABLE = [
    # ---- code spans: N-backtick fences pair only with an EQUAL run (CommonMark section 6.1) ----
    ("span-1", "CM 6.1", "use `@K@:` as a label", "ACCEPTED"),
    ("span-2", "CM 6.1", "use ``@K@:`` as a label", "ACCEPTED"),
    ("span-3", "CM 6.1", "use ```@K@:``` as a label", "ACCEPTED"),
    ("span-path", "CM 6.1", "use `x/@K@:` as a label", "ACCEPTED"),
    ("span-lone-run-inside", "CM 6.1", "``a`b`` then `@K@:` ok", "ACCEPTED"),
    ("span-longer-run-inside", "CM 6.1", "`foo `` bar` then `@K@:` ok", "ACCEPTED"),
    ("span-several", "CM 6.1", "`a` and ``@K@:`` and ```@K@:```", "ACCEPTED"),
    ("span-after-word", "CM 6.1", "x`@K@:` y", "ACCEPTED"),
    ("span-bare-after-span", "r1", "x `a` @K@: after a closed span", "REFUSED"),
    ("span-unequal-close", "r1", "x `@K@: mlv-app``", "REFUSED"),
    ("span-unequal-open", "r1", "x ``@K@: y` z", "REFUSED"),
    ("span-never-closed", "r1", "x ``@K@: mlv-app", "REFUSED"),
    ("span-with-spaces", "r2", "use `a @K@: b` as a label", "REFUSED"),
    ("span-crosses-rows", "r2", "use `@K@:\n  value` as a label", "REFUSED"),
    ("span-text-between-rows", "r2", "use `start\n  end` @K@: fused `tail\n  close`", "REFUSED"),
    ("span-closing-run-reused", "r4", "x `!`@K@:` git status", "REFUSED"),
    ("span-lone-run-skipped", "r6", "x ``a`!``@K@:`` git status", "REFUSED"),
    ("span-crosses-to-next-row", "r6", "x `a\n  !`@K@:` git status", "REFUSED"),
    ("span-opened-unpaired-then-later-row", "r6", "x ``a\ncheck: y `z`\n  !``@K@:`` git status", "REFUSED"),
    ("span-three-run-unpaired", "CM 6.1", "```a`` b `@K@:` c", "REFUSED"),
    # ---- backslash escapes: an odd number of backslashes makes the run text; an even number leaves it a delimiter ----
    ("escape-odd-1", "r2", "x \\` @K@: fused `", "REFUSED"),
    ("escape-odd-opener", "r5", "x \\`" + _TAIL, "REFUSED"),
    ("escape-odd-3", "r5", "x \\\\\\`" + _TAIL, "REFUSED"),
    ("escape-even-2", "r5", "x \\\\`" + _TAIL, "ACCEPTED"),
    ("escape-after-quotation", "r5", "x `@K@:` then \\`a` ok", "ACCEPTED"),
    ("escape-not-before-backtick", "CM 2.4", "a \\* b \\_ c `@K@:` d", "ACCEPTED"),
    # ---- entity and numeric character references: a reference is not a raw backtick and not a raw key ----
    ("entity-numeric-backtick", "CM 6.2", "x &#96;@K@:&#96; y", "REFUSED"),
    ("entity-named-backtick", "CM 6.2", "x &grave;@K@:&grave; y", "REFUSED"),
    ("entity-before-quotation", "CM 6.2", "x &amp; &lt;b&gt; &#96; `@K@:` y", "ACCEPTED"),
    ("entity-spells-the-key", "CM 6.2", "x &#99;heck: y &#114;ule: z", "ACCEPTED"),
    # ---- raw HTML: a backtick inside any of the five kinds is text ----
    ("html-tag-attribute", "r6", '<i title="`">' + _TAIL, "REFUSED"),
    ("html-tag-crosses-rows", "r6", '<i title="`"\n  >' + _TAIL, "REFUSED"),
    ("html-closing-tag", "CM 6.6", "</i `>" + _TAIL, "REFUSED"),
    ("html-comment", "r6", "<!-- ` -->" + _TAIL, "REFUSED"),
    ("html-processing-instruction", "CM 6.6", "<? ` ?>" + _TAIL, "REFUSED"),
    ("html-declaration", "CM 6.6", "<!DOCTYPE ` x>" + _TAIL, "REFUSED"),
    ("html-cdata", "CM 6.6", "<![CDATA[ ` ]]>" + _TAIL, "REFUSED"),
    ("html-quotation-before", "r6", 'use `@K@:` then <i title="x">y</i> and [t](u)', "ACCEPTED"),
    ("html-lt-inside-span", "CM 6.1", "a `x<y` b `@K@:` c", "ACCEPTED"),
    ("html-lt-unclassified", "fail-closed", "a < b and 3<4 then `@K@:` c", "REFUSED"),
    # ---- autolinks: an email autolink's local part may start with ANY of [A-Za-z0-9.!#$%&'*+/=?^_`{|}~-], a backtick included ----
    ("autolink-uri", "r6", "<http://a`b>" + _TAIL, "REFUSED"),
    ("autolink-email-shape", "CM 6.5", "<me@a`b.example>" + _TAIL, "REFUSED"),
    ("autolink-email-digit-initial", "adversary r1 A1", "<1`x@b>" + _TAIL, "REFUSED"),
    ("autolink-email-punct-initial", "adversary r1 A1", "<#`x@b>" + _TAIL, "REFUSED"),
    ("autolink-email-backtick-initial", "adversary r1 A1", "<`x@b>" + _TAIL, "REFUSED"),
    ("autolink-email-after-quotation", "CM 6.5", "use `@K@:` then <1x@b> ok", "ACCEPTED"),
    # ---- inline links and images, including nested brackets ----
    ("link-destination", "r6", "[t](http://a`b) " + _TAIL, "REFUSED"),
    ("link-title", "r6", '[t](u "`") ' + _TAIL, "REFUSED"),
    ("image-destination", "CM 6.4", "![img](http://a`b) " + _TAIL, "REFUSED"),
    ("link-nested-brackets", "CM 6.3", "[a [b] c](http://x`y) " + _TAIL, "REFUSED"),
    ("link-bracket-in-span", "CM 6.1", "see `](` then `@K@:` ok", "ACCEPTED"),
    ("link-text-holds-span", "CM 6.1", "[`@K@:`](u) as a link", "ACCEPTED"),
    ("link-then-quotation", "fail-closed", "see [t](u) and `@K@:` here", "REFUSED"),
    ("bracket-stray", "CM 6.3", "a ] b `@K@:` c", "ACCEPTED"),
    # ---- reference links and definitions ----
    ("reference-full", "CM 6.3", "[t][r`x] " + _TAIL, "REFUSED"),
    ("reference-collapsed-nested", "CM 6.3", "[[a]][r`x] " + _TAIL, "REFUSED"),
    ("reference-definition", "r6", "[t]: http://a`b " + _TAIL, "REFUSED"),
    ("reference-label-holds-span", "CM 6.1", "[r`x]a`!`@K@:` git status", "ACCEPTED"),
    ("reference-shortcut-then-quotation", "CM 6.3", "[x] done, then `@K@:` here", "ACCEPTED"),
    # ---- emphasis delimiters bind less tightly than code spans and never shift a backtick run ----
    ("emphasis-around", "CM 6.2", "*a* **b** _c_ `@K@:` ok", "ACCEPTED"),
    ("emphasis-span-crosses", "CM 6.1", "*a`b* x`!`@K@:` git status", "ACCEPTED"),
    # ---- block structure: a row that starts a reference definition, a `~~~` fence or indented code is not inline text at all ----
    ("block-refdef-label", "adversary r1 A1", "the rule\n  # details\n  [x`@K@:`]: /u", "REFUSED"),
    ("block-refdef-first", "adversary r1 A1", "x\n[`@K@:`]: /u", "REFUSED"),
    ("block-footnote-def", "CM 4.7", "x\n[^1]: note `@K@:` y", "REFUSED"),
    ("block-refdef-in-quote", "CM 4.7", "x\n> [`@K@:`]: /u", "REFUSED"),
    ("block-refdef-in-list", "CM 4.7", "x\n- [`@K@:`]: /u", "REFUSED"),
    ("block-tilde-fence", "adversary r1 A1", "x\n  ~~~\n  `@K@:` in the fence\n  ~~~", "REFUSED"),
    ("block-indented-code", "adversary r1 A1", "x\n\n    `@K@:` as code", "REFUSED"),
    ("block-indented-code-tab", "adversary r1 A1", "x\n\n\t`@K@:` as code", "REFUSED"),
    ("block-list-item-code", "CM 5.2", "x\n-     `@K@:` as code", "REFUSED"),
    ("block-quote-code", "CM 5.1", "x\n>     `@K@:` as code", "REFUSED"),
    # r2 A1: a container marker followed by a TAB (not a space) was read as inline text; the lead is now a fail-closed predicate
    ("block-tab-list-refdef", "adversary r2 A1", "the rule\n  -\t[x`@K@:`]: /u", "REFUSED"),
    ("block-tab-list-tilde-fence", "adversary r2 A1", "the rule\n  -\t~~~x`@K@:`", "REFUSED"),
    ("block-tab-list-indented-code", "adversary r2 A1", "the rule\n  -\t    x`@K@:`", "REFUSED"),
    ("block-tab-star-refdef", "adversary r2 A1", "x\n*\t[`@K@:`]: /u", "REFUSED"),
    ("block-tab-plus-refdef", "adversary r2 A1", "x\n+\t[`@K@:`]: /u", "REFUSED"),
    ("block-tab-ordered-refdef", "adversary r2 A1", "x\n1.\t[`@K@:`]: /u", "REFUSED"),
    ("block-tab-ordered-paren-refdef", "adversary r2 A1", "x\n1)\t[`@K@:`]: /u", "REFUSED"),
    ("block-tab-quote-refdef", "adversary r2 A1", "x\n>\t[`@K@:`]: /u", "REFUSED"),
    ("block-tab-nested-refdef", "adversary r2 A1", "x\n> -\t[`@K@:`]: /u", "REFUSED"),
    ("block-spaces-then-tab-refdef", "adversary r2 A1", "x\n- \t[`@K@:`]: /u", "REFUSED"),
    ("block-tab-list-quotation", "fail-closed", "x\n-\tnote `@K@:` here", "REFUSED"),
    ("block-nested-quotation", "CM 5.1", "x\n> - note `@K@:` here", "ACCEPTED"),
    ("block-ordered-quotation", "CM 5.2", "x\n1. note `@K@:` here", "ACCEPTED"),
    ("block-marker-without-space-is-text", "CM 5.2", "x\n-[x `@K@:` here", "ACCEPTED"),
    ("block-continuation-quotation", "CM 4.8", "x\n  note `@K@:` here", "ACCEPTED"),
    ("block-list-item-quotation", "CM 5.2", "x\n- note `@K@:` here", "ACCEPTED"),
    ("block-quote-quotation", "CM 5.1", "x\n> note `@K@:` here", "ACCEPTED"),
    ("block-heading-quotation", "CM 4.2", "x\n  # a `@K@:` heading", "ACCEPTED"),
    ("block-bracket-mid-row", "CM 6.3", "x\n  see [x`@K@:`] label", "ACCEPTED"),
    # ---- hard breaks ----
    ("hard-break-spaces", "CM 6.7", "x  \n  `@K@:` y", "ACCEPTED"),
    ("hard-break-backslash", "CM 6.7", "x\\\n  `@K@:` y", "ACCEPTED"),
    ("hard-break-inside-span", "CM 6.7", "x `a  \n  b` then `@K@:`", "REFUSED"),
]


def _screen_verdict(row: str, key: str) -> str:
    body = CARD_BODY.replace("rule: the rule\n", "rule: " + row.replace("@K@", key) + "\n", 1)
    try:
        ob.screen_card_field_keys(body)
    except ob.Refusal as e:
        assert e.code == "FIELD_KEY_FUSED"
        return "REFUSED"
    return "ACCEPTED"


@pytest.mark.parametrize("key", ob.CARD_FIELDS)
@pytest.mark.parametrize("row_id,source,row,verdict", _MARKUP_CLASS_TABLE, ids=[r[0] for r in _MARKUP_CLASS_TABLE])
def test_the_screen_judges_a_quoted_key_by_one_inline_pass_over_every_commonmark_class(row_id, source, row, verdict, key):
    assert _screen_verdict(row, key) == verdict, f"{row_id} ({source}): {row!r}"


def test_the_markup_class_table_covers_every_inline_class_and_both_verdicts():
    classes = {r[0].split("-")[0] for r in _MARKUP_CLASS_TABLE}
    assert classes >= {"span", "escape", "entity", "html", "autolink", "link", "image", "reference", "emphasis", "hard", "bracket"}
    assert {r[3] for r in _MARKUP_CLASS_TABLE} == {"ACCEPTED", "REFUSED"}
    assert len({r[0] for r in _MARKUP_CLASS_TABLE}) == len(_MARKUP_CLASS_TABLE)


# ---- G16: this file is hermetic against a git hook's environment, and the tracked tests below pin it (r14) ----
# SAFETY: every subprocess below points the git variables only at a DECOY repository built under tmp_path -- never at the repository
# under test. Running this file's own tests with GIT_DIR on a real repository once wrote core.bare=true into the shared board config.
# The names of these tests deliberately contain neither "card_validator" nor "fused_field_key": the subprocess runs exactly that -k subset
# of this same file, and a match would make the subset run itself.
_HERMETIC_SUBSET = "card_validator or fused_field_key"


def _decoy_repository(tmp_path: Path) -> Path:
    decoy = tmp_path / "decoy"
    decoy.mkdir()
    git(decoy, "init", "-q")
    (decoy / "payload.txt").write_text("decoy payload\n", encoding="utf-8")
    git(decoy, "add", "payload.txt")
    git(decoy, "commit", "-q", "-m", "decoy commit")
    return decoy


def _decoy_digest(decoy: Path) -> dict[str, str]:
    """sha256 of EVERY file under the decoy's gitdir (HEAD, config, index, refs/, hooks/, info/, objects/, logs/ ...), keyed by its relative posix path,
    from one sorted walk (Grok G18, r15: the former fixed list missed hooks/ and info/, which this module's `install-hooks` writes)."""
    gitdir = decoy / ".git"
    import hashlib
    return {p.relative_to(gitdir).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(gitdir.rglob("*")) if p.is_file()}


def _run_subset_under_decoy_git_variables(tmp_path: Path, only_git_dir: bool = False) -> tuple[subprocess.CompletedProcess, dict[str, str], dict[str, str]]:
    """Run the card subset in a subprocess with the git locator variables a hook exports, pointed at a decoy. `only_git_dir` exports GIT_DIR alone:
    the work tree is then each fixture's own cwd, so an unguarded fixture's `git add` / `git commit` succeed AGAINST THE DECOY and change it."""
    decoy = _decoy_repository(tmp_path)
    before = _decoy_digest(decoy)
    env = {**os.environ, "GIT_DIR": str(decoy / ".git")}
    if not only_git_dir:
        env.update({"GIT_WORK_TREE": str(decoy), "GIT_INDEX_FILE": str(decoy / ".git" / "index")})
    proc = subprocess.run([sys.executable, "-m", "pytest", str(Path(__file__).resolve()), "-k", _HERMETIC_SUBSET, "-q", "-p", "no:cacheprovider",
                           f"--basetemp={tmp_path / 'inner-basetemp'}"], capture_output=True, text=True, env=env, cwd=str(tmp_path), timeout=900)
    return proc, before, _decoy_digest(decoy)


def test_hermetic_the_card_subset_passes_with_git_variables_pointed_at_another_repository(tmp_path):
    proc, _before, _after = _run_subset_under_decoy_git_variables(tmp_path)
    assert proc.returncode == 0, proc.stdout[-3000:] + proc.stderr[-1000:]
    assert re.search(r"\d+ passed", proc.stdout), proc.stdout[-1000:]


def test_hermetic_the_card_subset_leaves_the_decoy_repository_byte_identical(tmp_path):
    proc, before, after = _run_subset_under_decoy_git_variables(tmp_path, only_git_dir=True)
    assert re.search(r"\d+ (passed|failed)", proc.stdout), "the subset did not run any test:\n" + proc.stdout[-1500:] + proc.stderr[-500:]
    assert before and set(before) >= {"HEAD", "config", "index"}
    assert after == before, f"a fixture wrote into the repository the git variables named: {sorted(k for k in before if before[k] != after.get(k))}"


def test_hermetic_collecting_this_file_does_not_change_the_environment_for_another_module(tmp_path):
    decoy = _decoy_repository(tmp_path)
    probe = tmp_path / "test_zz_environment_probe.py"
    probe.write_text("import os\n\n\ndef test_probe_env_keeps_git_dir():\n    assert os.environ.get('GIT_DIR') == " + repr(str(decoy / ".git")) + "\n",
                     encoding="utf-8")
    env = {**os.environ, "GIT_DIR": str(decoy / ".git")}
    # this file is collected FIRST, then the probe module runs alone (-k deselects every test here): a module-level pop would already have run.
    proc = subprocess.run([sys.executable, "-m", "pytest", str(Path(__file__).resolve()), str(probe), "-k", "probe_env", "-q", "-p", "no:cacheprovider",
                           f"--rootdir={tmp_path}", f"--basetemp={tmp_path / 'inner-basetemp'}"], capture_output=True, text=True, env=env,
                          cwd=str(tmp_path), timeout=300)
    assert proc.returncode == 0 and re.search(r"1 passed", proc.stdout), proc.stdout[-2000:] + proc.stderr[-1000:]


def test_hermetic_the_decoy_digest_sees_a_hook_written_through_a_leaked_git_dir(tmp_path):
    """Grok G18 (r15): a fixture that leaks the decoy's GIT_DIR and writes hooks/ (this module has `install-hooks`) must change the digest, or the
    byte-identical test above proves less than its name says. The write goes where git itself resolves `hooks/x` under that GIT_DIR: a decoy, never this repo."""
    decoy = _decoy_repository(tmp_path)
    before = _decoy_digest(decoy)
    leaked = {**os.environ, "GIT_DIR": str(decoy / ".git")}
    hook = Path(subprocess.run(["git", "rev-parse", "--git-path", "hooks/x"], capture_output=True, text=True, check=True, env=leaked, cwd=str(tmp_path)).stdout.strip())
    if not hook.is_absolute():
        hook = tmp_path / hook
    assert hook.resolve().is_relative_to((decoy / ".git").resolve()), hook
    hook.parent.mkdir(exist_ok=True)
    hook.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    after = _decoy_digest(decoy)
    assert after != before and set(after) - set(before) == {"hooks/x"}, sorted(set(after) ^ set(before))
    # info/ and a new loose object are under the same walk
    (decoy / ".git" / "info").mkdir(exist_ok=True)
    (decoy / ".git" / "info" / "exclude").write_text("leaked\n", encoding="utf-8")
    assert _decoy_digest(decoy)["info/exclude"] != after.get("info/exclude")
    subprocess.run(["git", "hash-object", "-w", "--stdin"], input="leaked object\n", capture_output=True, text=True, check=True, env=leaked, cwd=str(tmp_path))
    assert len([k for k in _decoy_digest(decoy) if k.startswith("objects/")]) > len([k for k in after if k.startswith("objects/")])


def test_hermetic_the_dropped_names_are_exactly_what_git_reports_as_repository_local():
    reported = subprocess.run(["git", "rev-parse", "--local-env-vars"], capture_output=True, text=True, check=True).stdout.split()
    assert reported and "GIT_DIR" in reported and "GIT_INDEX_FILE" in reported and "GIT_WORK_TREE" in reported
    assert set(_GIT_LOCAL_ENV_VARS) == set(reported)
