"""Tests for the hook commands of tools/coordination/doctrine_outbox.py: `check`, `pre-push`,
`stop`, `session-start`, `install-hooks`, and the `check-range` alias.

The tool is ONE file for the whole fleet and takes every project value from a config. These tests
configure it with the fleet bus reference's own paths (items under coordination/doctrine-outbox/ with
a sent/ directory, the three finding-path regexes, `master` as the ref, the bare trailer grammar), the
shape a project that adopts the shared tool for the bus's hooks runs. Every repository is a throwaway
under pytest's tmp_path; nothing touches the network or the real bus.

Named mutations (each turns the named test red, then is reverted):
  H1  pre-push ignores the remote ref filter           -> test_pre_push_ignores_a_push_to_another_branch
  H2  check() counts a just-committed item as stale    -> test_check_passes_a_fresh_item_and_refuses_a_stale_one
  H3  stop() ignores stop_hook_active                  -> test_stop_blocks_once_then_yields
"""
from __future__ import annotations

import ast
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import time
import typing
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOL_SRC = REPO_ROOT / "tools" / "coordination" / "doctrine_outbox.py"
TOOL_REL = "coordination/tools/doctrine_outbox.py"
OUTBOX_DIR = "coordination/doctrine-outbox"

BUS_STYLE_CONFIG = {
    "schema": "doctrine-outbox-config.v1",
    "project": "fixture",
    "tool_rel": TOOL_REL,
    "default_ref": "master",
    "default_range": "origin/master..master",
    "outbox_dir": OUTBOX_DIR,
    "sent_dir": "sent",
    "state_dir": "local-state/outbox",
    "finding_path_regexes": [r"^coordination/tools/[^/]+\.py$", r"^coordination/harvest/[^/]+\.(py|ps1)$", r"^CLAUDE\.md$"],
    "trailer_mode": "bare",
    "pre_push_refs": ["refs/heads/master"],
}

GIT_ID = ["-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "core.autocrlf=false", "-c", "core.safecrlf=false"]
ZEROS = "0" * 40


def load_tool(config_path: Path):
    """A fresh module instance configured from `config_path`, so tests never share state."""
    spec = importlib.util.spec_from_file_location(f"doctrine_outbox_hooks_{time.monotonic_ns()}", TOOL_SRC)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    mod.configure(mod.load_config(config_path), config_path)
    return mod


def git(repo: Path, *args: str, env: dict[str, str] | None = None) -> str:
    result = subprocess.run(["git", "-C", str(repo), *GIT_ID, *args], capture_output=True, text=True,
                            env={**os.environ, **env} if env else None)
    assert result.returncode == 0, f"git {args} failed: {result.stderr}"
    return result.stdout.strip()


def dated(seconds_ago: float) -> dict[str, str]:
    stamp = f"{int(time.time() - seconds_ago)} +0000"
    return {"GIT_AUTHOR_DATE": stamp, "GIT_COMMITTER_DATE": stamp}


def item_text(target: str = "TRAPS.md", body: str = "### A finding\nWhat happened and the fix.\n") -> str:
    return f"---\ntarget: {target}\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n---\n{body}"


def commit(repo: Path, files: dict[str, str], message: str, env: dict[str, str] | None = None) -> str:
    for rel, text in files.items():
        path = repo / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8", newline="\n")
        git(repo, "add", rel)
    git(repo, "commit", "-m", message, env=env)
    return git(repo, "rev-parse", "HEAD")


@pytest.fixture(autouse=True)
def _pin_runner_identity(monkeypatch):
    """gather_deny_terms() reads this machine's host and account name; pin them to values that occur
    nowhere in the fixture bodies so no test depends on the runner it lands on."""
    monkeypatch.setenv("COMPUTERNAME", "OUTBOXTESTHOST")
    monkeypatch.setenv("USERNAME", "outboxtestacct")
    monkeypatch.setenv("USER", "outboxtestacct")
    monkeypatch.setenv("USERPROFILE", "C:\\Users\\outboxtestacct")
    monkeypatch.setenv("HOME", "C:\\Users\\outboxtestacct")
    monkeypatch.delenv("DOCTRINE_OUTBOX_CONFIG", raising=False)


@pytest.fixture
def ob(tmp_path, monkeypatch):
    cfg = tmp_path / "bus-style.config.json"
    cfg.write_text(json.dumps(BUS_STYLE_CONFIG), encoding="utf-8")
    mod = load_tool(cfg)
    monkeypatch.setattr(mod.socket, "gethostname", lambda: "outboxtestrunner")
    return mod


# COST (CI-SHARD8-GUARDRAILS-COST-1): the project below took seven git processes to build and was rebuilt for
# every test that asks for `repo`. It is now built once per pytest session by `_build_repo` (body unchanged) and
# each test gets a private copy of that directory tree. The copy holds no remote, hence no absolute path.
_REPO_TEMPLATE = {}


@pytest.fixture
def repo(tmp_path, tmp_path_factory):
    """A fixture project on master: the tool at its configured path, the outbox README, one root commit."""
    if "dir" not in _REPO_TEMPLATE:
        template = tmp_path_factory.mktemp("hooks-repo-template")
        _build_repo(template)
        _REPO_TEMPLATE["dir"] = template
    r = tmp_path / "project"
    shutil.copytree(_REPO_TEMPLATE["dir"] / "project", r)
    return r


def _build_repo(tmp_path):
    r = tmp_path / "project"
    r.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "master", str(r)], check=True, capture_output=True, text=True)
    commit(r, {TOOL_REL: TOOL_SRC.read_text(encoding="utf-8"),
               "doctrine-outbox.config.json": json.dumps(BUS_STYLE_CONFIG),
               f"{OUTBOX_DIR}/README.md": "# outbox\n"},
           "init\n\nDoctrine-Export: none\n")
    return r


@pytest.fixture
def pushed_repo(repo, tmp_path):
    """`repo` plus a bare origin that already holds master, so `origin/master..master` resolves."""
    origin = tmp_path / "stop-origin.git"
    subprocess.run(["git", "init", "-q", "--bare", "-b", "master", str(origin)], check=True, capture_output=True, text=True)
    git(repo, "remote", "add", "origin", str(origin))
    git(repo, "push", "-q", "origin", "master")
    return repo


def push_line(local: str, remote: str = ZEROS, remote_ref: str = "refs/heads/master") -> str:
    return f"refs/heads/master {local} {remote_ref} {remote}\n"


def run_pre_push(ob, repo: Path, monkeypatch, stdin_text: str) -> int:
    monkeypatch.setattr(sys, "stdin", io.StringIO(stdin_text))
    return ob.main(["pre-push", str(repo), "origin", "https://example.invalid/x.git"])


# ---------- the tool carries no project value ----------

CANDIDATE_BUS_PATH = "tools/factory/doctrine_outbox.py"
# The steward is handed ONE live card for the merged tool, naming its digest: HANDOFF_CARD, the newest. Its `supersedes:`
# field names the card it replaces (EARLIER_CARDS), whose digest is stale once the tool changes. A card already sent to the
# bus is never edited to refresh that digest: a changed body is a new idempotency key, so it would publish twice
# (OUTBOX-SENT-CARD-NEVER-EDITED-1; the guard is test_a_commit_that_edits_a_sent_item_is_refused_by_name_and_key). A tool
# change adds the next superseding card instead. test_the_steward_handoff_card_supersedes_the_earlier_card derives the name
# from that card's own heading. ROUTE_EXERCISE_CARD is the oldest, long since superseded; only its static route text is checked.
HANDOFF_CARD = REPO_ROOT / "doctrine-outbox" / "20261113-doctrine-outbox-markup-class-completeness-candidate.md"
EARLIER_CARDS = (REPO_ROOT / "doctrine-outbox" / "20261112-doctrine-outbox-fused-field-key-candidate.md",)
OLDER_SENT_CARDS = (REPO_ROOT / "doctrine-outbox" / "20261023-doctrine-outbox-nlf-old-git-refuse-candidate.md",
                    REPO_ROOT / "doctrine-outbox" / "20261109-doctrine-outbox-scratch-removal-hardening-candidate.md",
                    REPO_ROOT / "doctrine-outbox" / "20261020-doctrine-outbox-markup-forms-candidate.md",
                    REPO_ROOT / "doctrine-outbox" / "20261022-doctrine-outbox-comment-history-candidate.md",
                    REPO_ROOT / "doctrine-outbox" / "20261022-doctrine-outbox-sent-item-guard-candidate.md",
                    REPO_ROOT / "doctrine-outbox" / "20261022-doctrine-outbox-sent-ledger-read-candidate.md")
ROUTE_EXERCISE_CARD = REPO_ROOT / "doctrine-outbox" / "20261017-doctrine-outbox-route-exercise-candidate.md"
OUTBOX_README = REPO_ROOT / "doctrine-outbox" / "README.md"


def _bus_candidate() -> dict:
    return json.loads((REPO_ROOT / "doctrine-outbox.config.json").read_text(encoding="utf-8"))["bus_candidate"]


def test_candidate_matches_the_recorded_digest():
    """This file is the candidate for the bus's tools/factory/doctrine_outbox.py; `bus_candidate.sha256_lf`
    in the repo-root config records the digest of its LF bytes, so a local edit (or a CRLF checkout)
    cannot drift from what the steward is asked to land."""
    lf = TOOL_SRC.read_bytes().replace(b"\r\n", b"\n")
    assert hashlib.sha256(lf).hexdigest() == _bus_candidate()["sha256_lf"]


def test_the_steward_handoff_card_names_the_candidate_digest():
    """The card that asks the bus steward to adopt this file quotes its digest; it must not go stale."""
    assert _bus_candidate()["sha256_lf"] in HANDOFF_CARD.read_text(encoding="utf-8")


def test_the_steward_handoff_card_supersedes_the_earlier_card():
    """Structural evidence, not a narrated history: the card's single `supersedes:` field names the card it replaces by
    the `## ` id that card carries, so a card that drops out of that field (or is renamed) fails here."""
    fields = [line for line in HANDOFF_CARD.read_text(encoding="utf-8").splitlines() if line.startswith("supersedes:")]
    assert len(fields) == 1, fields
    for earlier in EARLIER_CARDS:
        ids = [line[3:].strip() for line in earlier.read_text(encoding="utf-8").splitlines() if line.startswith("## ")]
        assert len(ids) == 1 and ids[0] in fields[0], (earlier.name, ids, fields[0])


def test_only_the_live_handoff_card_carries_the_current_digest_and_the_sent_ones_are_not_chased():
    """The earlier cards are SENT. Requiring them to quote today's digest is what forced #533 and #537 to edit them and
    republish; they keep the digest they were sent with, and the superseding card carries the current one."""
    current = _bus_candidate()["sha256_lf"]
    assert current in HANDOFF_CARD.read_text(encoding="utf-8")
    for sent in (ROUTE_EXERCISE_CARD, *OLDER_SENT_CARDS, *EARLIER_CARDS):
        assert current not in sent.read_text(encoding="utf-8"), f"{sent.name} was edited to chase the digest"


PIN_AWARE_FOLLOW_UP = "OUTBOX-PIN-AWARE-TOOL-AT-REF-1"


def test_surfaces_keep_the_local_copy_and_name_the_pin_aware_follow_up():
    """Without `tool_pin` the installed hook runs `$REPO_ROOT/<tool_rel>` and debt/drain need `tool_rel` at the
    ref, so a project that deletes its copy after pinning bricks its own pushes (CoS repro on a4480947). Every
    surface that describes the route must say the copy stays until the pin-aware release, and name it."""
    assert _bus_candidate()["bus_path"] == CANDIDATE_BUS_PATH
    surfaces = {
        "config": (REPO_ROOT / "doctrine-outbox.config.json").read_text(encoding="utf-8"),
        "card": HANDOFF_CARD.read_text(encoding="utf-8"),
        "route-exercise card": ROUTE_EXERCISE_CARD.read_text(encoding="utf-8"),
        "readme": OUTBOX_README.read_text(encoding="utf-8"),
        "tool docstring": ast.get_docstring(ast.parse(TOOL_SRC.read_text(encoding="utf-8"))) or "",
    }
    for name, text in surfaces.items():
        assert "factory-pins" in text and CANDIDATE_BUS_PATH in text, f"{name} does not name the bus pin route"
        assert PIN_AWARE_FOLLOW_UP in text, f"{name} does not name the pin-aware follow-up"
        assert "conjugal-reference" not in text, f"{name} still names the deleted reference directory"
        assert not re.search(r"\bvendor(s|ed|ing)?\b|re-vendor", text, re.IGNORECASE), f"{name} still tells a project to vendor a copy"
        # r5's pattern flagged the card's own "Only after it ships does a project delete its copy". A sentence that
        # makes the deletion conditional on the pin-aware release is the rule, not a violation of it.
        unconditional = [s for s in re.split(r"(?<=[.!?])\s+|\n", text)
                         if re.search(r"deletes? (its|their|the) (own )?(local )?copy|keeping no copy|keeps no copy", s, re.IGNORECASE)
                         and not re.search(r"\bonly after\b|\buntil\b|\bonce\b", s, re.IGNORECASE)]
        assert not unconditional, f"{name} still tells a project to delete its copy: {unconditional}"


# ---------- the card's route, run end to end against the bus's own pin-runner ----------

# The bus clone, when there is one, comes only from the FACTORY_BUS_CLONE environment variable, read directly below; there is no default path.
RUNNER_BUS_PATH = "tools/factory/pin-runner.py"
# r7 (CoS r6 improvement 2): hosted CI has no bus clone, so this route test used to skip there and never ran
# where it matters. The bus runner now travels with the tests as DATA (a .py.txt, outside the python census),
# pinned by bus SHA and sha256 in the sidecar. FACTORY_BUS_CLONE, when set, is checked AGAINST the fixture.
RUNNER_FIXTURE_DIR = Path(__file__).resolve().parent / "fixtures"
RUNNER_FIXTURE_META = RUNNER_FIXTURE_DIR / "pin-runner.bus-49009d20.json"


def _runner_fixture() -> bytes:
    """The committed copy of the bus runner (LF bytes), proven against the sidecar's recorded digest. A missing
    or altered fixture FAILS: this test has no skip, so CI can never pass by not running it."""
    meta = json.loads(RUNNER_FIXTURE_META.read_text(encoding="utf-8"))
    assert meta["bus_path"] == RUNNER_BUS_PATH and re.fullmatch(r"[0-9a-f]{40}", meta["bus_sha"])
    data = (RUNNER_FIXTURE_DIR / f"pin-runner.bus-{meta['bus_sha'][:8]}.py.txt").read_bytes().replace(b"\r\n", b"\n")
    assert len(data) == meta["bytes"], f"fixture is {len(data)} bytes, the sidecar records {meta['bytes']}"
    assert hashlib.sha256(data).hexdigest() == meta["sha256_lf"], "the pin-runner fixture differs from its recorded sha256"
    assert hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest() == meta["git_blob_id"], "fixture is not the recorded git blob"
    return data


def _live_bus_runner(clone: str) -> bytes | None:
    """The bytes of the clone's master pin-runner, read with `git cat-file` (never a write into the bus clone);
    None when the clone cannot supply them."""
    if not clone or not (Path(clone) / ".git").exists():
        return None
    for ref in ("origin/master", "master"):
        proc = subprocess.run(["git", "--no-optional-locks", "-C", clone, "cat-file", "blob", f"{ref}:{RUNNER_BUS_PATH}"],
                              capture_output=True, env={**os.environ, "GIT_OPTIONAL_LOCKS": "0"})
        if proc.returncode == 0 and proc.stdout:
            return proc.stdout.replace(b"\r\n", b"\n")
    return None


def _read_only_bus_runner() -> bytes:
    """The pin-runner the route test runs: always the committed fixture. With FACTORY_BUS_CLONE set, the live
    clone's blob must equal the fixture; a bus that moved on fails here, naming the refresh, rather than letting
    the fixture rot into a test of bytes the bus no longer ships."""
    fixture = _runner_fixture()
    clone = os.environ.get("FACTORY_BUS_CLONE", "")
    if clone:
        live = _live_bus_runner(clone)
        assert live is not None, f"FACTORY_BUS_CLONE={clone!r} holds no {RUNNER_BUS_PATH} on origin/master or master"
        assert live == fixture, (f"the bus clone's {RUNNER_BUS_PATH} differs from {RUNNER_FIXTURE_META.name}'s fixture; "
                                 "review the new blob, then replace the .py.txt and the sidecar values")
    return fixture


def test_runner_fixture_is_proven_and_the_route_test_has_no_skip_path(tmp_path, monkeypatch):
    """CoS r6 improvement 2: under CI (CI set, no bus clone anywhere) the route test must run on the fixture; a
    drifted clone must fail rather than skip; and the route test must not contain a skip."""
    monkeypatch.setenv("CI", "true")
    monkeypatch.delenv("FACTORY_BUS_CLONE", raising=False)
    fixture = _read_only_bus_runner()
    assert fixture.startswith(b"#!/usr/bin/env python3") and b"def cmd_install" in fixture
    assert json.loads(RUNNER_FIXTURE_META.read_text(encoding="utf-8"))["bus_sha"][:8] in RUNNER_FIXTURE_META.name
    src = Path(__file__).read_text(encoding="utf-8")
    for fn in ("_runner_fixture", "_read_only_bus_runner", "test_the_steward_cards_route_runs_end_to_end_against_the_bus_pin_runner"):
        body = src[src.index(f"def {fn}("):]
        body = body[:body.index("\ndef ", 1)] if "\ndef " in body[1:] else body
        assert "pytest.skip" not in body and "skipif" not in body, f"{fn} can skip"
    route_def = "def test_the_steward_cards_route_runs_end_to_end_against_the_bus_pin_runner("
    decorators = src[src.index("\n" + route_def) - 160:src.index("\n" + route_def)]   # a marker above the def would be a skip too
    assert "mark.skip" not in decorators and "mark.xfail" not in decorators
    # A clone whose blob equals the fixture passes; a clone whose blob drifted fails loudly.
    bus = tmp_path / "bus"
    (bus / "tools" / "factory").mkdir(parents=True)
    subprocess.run(["git", "init", "-q", "-b", "master", str(bus)], check=True, capture_output=True, text=True)
    (bus / RUNNER_BUS_PATH).write_bytes(fixture)
    git(bus, "add", "-A")
    git(bus, "commit", "-m", "same runner")
    monkeypatch.setenv("FACTORY_BUS_CLONE", str(bus))
    assert _read_only_bus_runner() == fixture
    (bus / RUNNER_BUS_PATH).write_bytes(fixture + b"# drift\n")
    git(bus, "commit", "-am", "bus moved on")
    with pytest.raises(AssertionError, match="differs from"):
        _read_only_bus_runner()


def _card_command(fragment: str) -> str:
    """The backticked `python factory-pins/pin-runner.py ...` command in the steward card that carries `fragment`."""
    text = HANDOFF_CARD.read_text(encoding="utf-8")
    found = re.search(r"`(python factory-pins/pin-runner\.py " + re.escape(fragment) + r"[^`]*)`", text)
    assert found, f"the steward card has no `python factory-pins/pin-runner.py {fragment} ...` command"
    return found.group(1)


def _argv(command: str, **fill: str) -> list[str]:
    argv = shlex.split(command)
    assert argv[0] == "python"
    return [sys.executable, *[fill.get(a, a) for a in argv[1:]]]


def test_the_steward_cards_route_runs_end_to_end_against_the_bus_pin_runner(tmp_path):
    """The first instance of ruling candidate steward-handoff-card-route-is-live-and-exercised-r1: a
    steward card ships only with a test that RUNS its route against the bus's current share model.

    A scratch bus holds bus master's real tools/factory/pin-runner.py and this tool at the bus path the
    card names. A scratch consumer follows the card's own commands: adopt the runner, pin the tool with
    --reviewer/--reason, run it by pin with --config (install-hooks, then session-start), and then pushes
    through the hook that run installed. The consumer sets no `tool_pin`, so it KEEPS its local copy: the hook and
    the debt checks read it. Never writes into the real bus repository."""
    runner = _read_only_bus_runner()
    pin_cmd, run_cmd = _card_command("pin doctrine-outbox"), _card_command("run doctrine-outbox")
    assert "--reviewer" in pin_cmd and "--reason" in pin_cmd, "the card's pin command is refused by the runner without these"
    assert "--config" in run_cmd, "a pinned run executes from a temp directory and cannot find the config without --config"

    bus = tmp_path / "scratch-bus"
    bus.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "master", str(bus)], check=True, capture_output=True, text=True)
    (bus / "tools" / "factory").mkdir(parents=True)
    (bus / RUNNER_BUS_PATH).write_bytes(runner)
    (bus / CANDIDATE_BUS_PATH).write_bytes(TOOL_SRC.read_bytes().replace(b"\r\n", b"\n"))
    git(bus, "add", "-A")
    git(bus, "commit", "-m", "scratch bus: the runner at bus master plus the candidate")
    bus_sha = git(bus, "rev-parse", "HEAD")

    consumer = tmp_path / "consumer"
    consumer.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "master", str(consumer)], check=True, capture_output=True, text=True)
    config = {**BUS_STYLE_CONFIG, "project": "consumer", "tool_rel": "tools/coordination/doctrine_outbox.py",
              "state_dir": ".state/outbox", "finding_path_regexes": [r"^agents/[^/]+\.md$"]}
    commit(consumer, {"doctrine-outbox.config.json": json.dumps(config),
                      "tools/coordination/doctrine_outbox.py": TOOL_SRC.read_text(encoding="utf-8"),
                      f"{OUTBOX_DIR}/README.md": "# outbox\n"},
           "init\n\nDoctrine-Export: none\n")
    (consumer / "factory-pins").mkdir()
    (consumer / "factory-pins" / "pin-runner.py").write_bytes(runner)
    commit(consumer, {"docs/readme.md": "x\n"}, "docs\n\nDoctrine-Export: none\n")
    origin = tmp_path / "origin.git"
    subprocess.run(["git", "init", "-q", "--bare", "-b", "master", str(origin)], check=True, capture_output=True, text=True)
    git(consumer, "remote", "add", "origin", str(origin))
    git(consumer, "push", "-q", "origin", "master")   # before the guard exists

    env = {**os.environ, "FACTORY_BUS_CLONE": str(bus), "FACTORY_PINS_CACHE": str(tmp_path / "blob-cache")}

    def sh(argv: list[str]) -> subprocess.CompletedProcess:
        return subprocess.run(argv, cwd=consumer, capture_output=True, text=True, env=env)

    adopt = sh([sys.executable, "factory-pins/pin-runner.py", "adopt-runner", "--commit", bus_sha])
    assert adopt.returncode == 0, adopt.stderr
    pin = sh(_argv(pin_cmd, **{"<bus-sha>": bus_sha, "<who>": "r5-e2e", "<why>": "route test"}))
    assert pin.returncode == 0, pin.stderr
    pins = json.loads((consumer / "factory-pins" / "factory-pins.json").read_text(encoding="utf-8"))
    assert pins["tools"]["doctrine-outbox"]["path"] == CANDIDATE_BUS_PATH and pins["tools"]["doctrine-outbox"]["commit"] == bus_sha

    def by_pin(*command: str) -> subprocess.CompletedProcess:
        return sh(_argv(run_cmd, **{"<command>": command[0]}) + list(command[1:]))

    # Without --config the pinned bytes cannot find the project's values: the reason the card must carry it.
    bare = sh([sys.executable, "factory-pins/pin-runner.py", "run", "doctrine-outbox", "--", "check-commits"])
    assert bare.returncode == 2 and "CONFIG_ABSENT" in bare.stderr, (bare.returncode, bare.stderr)

    hooked = by_pin("install-hooks")
    assert hooked.returncode == 0 and hooked.stdout.strip() == "installed", (hooked.stdout, hooked.stderr)
    started = by_pin("session-start")
    assert started.returncode == 0, started.stderr
    assert "TOOL_ABSENT_AT_REF" not in started.stdout and "UNKNOWN" not in started.stdout, started.stdout
    assert "pre-push guard: present" in started.stdout and "no unsent doctrine items" in started.stdout, started.stdout

    # The hook the pinned run installed guards a real push. A clean push passes (the guard ran and said yes)...
    commit(consumer, {"docs/notes.md": "prose\n"}, "docs only")
    clean = sh(["git", "push", "origin", "master"])
    assert clean.returncode == 0, clean.stderr
    # ...and the same hook refuses an undeclared finding-path commit, which proves it ran at all.
    commit(consumer, {"agents/new.md": "rule\n"}, "undeclared finding path")
    refused = sh(["git", "push", "origin", "master"])
    assert refused.returncode != 0 and "PUSH REFUSED" in refused.stderr and "agents/new.md" in refused.stderr, refused.stderr
    git(consumer, "commit", "--amend", "-m", "declared\n\nDoctrine-Export: none\n")
    allowed = sh(["git", "push", "origin", "master"])
    assert allowed.returncode == 0, allowed.stderr
    assert (consumer / "tools" / "coordination" / "doctrine_outbox.py").is_file()   # no tool_pin: the copy stays


# ---------- OUTBOX-PIN-AWARE-TOOL-AT-REF-1: the hook and the ref check accept a pinned tool ----------

PIN_NAME = "doctrine-outbox"
# Named mutations (each turns the named tests red, then is reverted):
#   P1  the hook always runs `$REPO_ROOT/<tool_rel>`           -> test_installed_hook_runs_the_pin_when_the_local_copy_is_gone
#   P2  require_tool_at_ref always demands the file at tool_rel -> test_the_ref_check_accepts_a_pin_in_place_of_the_local_copy


def _pinned_consumer(tmp_path: Path, tool_rel: str | None = "tools/coordination/doctrine_outbox.py") -> tuple[Path, dict[str, str], Path]:
    """A consumer that runs the tool BY PIN and keeps NO copy of it. Its config names `tool_pin`; `tool_rel` is the
    path of the copy it deleted (what a project's config says right after the deletion), or absent when None. A
    scratch bus holds the bus runner and this tool at the bus path; the consumer adopts the runner and pins the
    tool exactly as the steward card says. Returns (repo, env for git, config path)."""
    runner = _read_only_bus_runner()
    bus = tmp_path / "scratch-bus"
    (bus / "tools" / "factory").mkdir(parents=True)
    subprocess.run(["git", "init", "-q", "-b", "master", str(bus)], check=True, capture_output=True, text=True)
    (bus / RUNNER_BUS_PATH).write_bytes(runner)
    (bus / CANDIDATE_BUS_PATH).write_bytes(TOOL_SRC.read_bytes().replace(b"\r\n", b"\n"))
    git(bus, "add", "-A")
    git(bus, "commit", "-m", "scratch bus: the runner plus the candidate")
    bus_sha = git(bus, "rev-parse", "HEAD")

    consumer = tmp_path / "pinned-consumer"
    consumer.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "master", str(consumer)], check=True, capture_output=True, text=True)
    config = {k: v for k, v in BUS_STYLE_CONFIG.items() if k != "tool_rel"}
    config.update(project="consumer", tool_pin=PIN_NAME, state_dir=".state/outbox", finding_path_regexes=[r"^agents/[^/]+\.md$"])
    if tool_rel is not None:
        config["tool_rel"] = tool_rel
    cfg_path = consumer / "doctrine-outbox.config.json"
    commit(consumer, {"doctrine-outbox.config.json": json.dumps(config), f"{OUTBOX_DIR}/README.md": "# outbox\n"},
           "init\n\nDoctrine-Export: none\n")
    (consumer / "factory-pins").mkdir()
    (consumer / "factory-pins" / "pin-runner.py").write_bytes(runner)
    env = {**os.environ, "FACTORY_BUS_CLONE": str(bus), "FACTORY_PINS_CACHE": str(tmp_path / "blob-cache")}

    def sh(argv: list[str]) -> subprocess.CompletedProcess:
        return subprocess.run(argv, cwd=consumer, capture_output=True, text=True, env=env)

    adopt = sh([sys.executable, "factory-pins/pin-runner.py", "adopt-runner", "--commit", bus_sha])
    assert adopt.returncode == 0, adopt.stderr
    pin = sh([sys.executable, "factory-pins/pin-runner.py", "pin", PIN_NAME, "--commit", bus_sha, "--path", CANDIDATE_BUS_PATH,
              "--reviewer", "pin-aware-fixture", "--reason", "fixture"])
    assert pin.returncode == 0, pin.stderr
    git(consumer, "add", "-A")
    git(consumer, "commit", "-m", "pin the tool\n\nDoctrine-Export: none\n")
    origin = tmp_path / "pinned-origin.git"
    subprocess.run(["git", "init", "-q", "--bare", "-b", "master", str(origin)], check=True, capture_output=True, text=True)
    git(consumer, "remote", "add", "origin", str(origin))
    git(consumer, "push", "-q", "origin", "master")   # before the guard exists
    return consumer, env, cfg_path


def test_installed_hook_runs_the_pin_when_the_local_copy_is_gone(tmp_path):
    """CoS repro on a4480947: a project that pins the shared outbox and deletes its copy bricked its own
    pushes, because the hook ran `$REPO_ROOT/<tool_rel>`. With `tool_pin` in the config the hook runs the pin
    through the vendored runner, with the config handed over, and guards a real push with no copy anywhere."""
    consumer, env, cfg_path = _pinned_consumer(tmp_path)
    ob = load_tool(cfg_path)
    assert ob.TOOL_PIN == PIN_NAME and ob.TOOL_REL, "the config still names the deleted copy"
    assert not [p for p in git(consumer, "ls-files").splitlines() if p.endswith("doctrine_outbox.py")], "the fixture must hold no copy"
    assert ob.install_pre_push(consumer) == "installed"
    hook = (consumer / ".git" / "hooks" / "pre-push").read_text(encoding="utf-8")
    assert "factory-pins/pin-runner.py" in hook and f"run {PIN_NAME} --" in hook and "DOCTRINE_OUTBOX_CONFIG=" in hook
    assert ob.TOOL_REL not in hook
    assert ob.install_pre_push(consumer) == "present"   # idempotent for the pinned shape too

    def push() -> subprocess.CompletedProcess:
        return subprocess.run(["git", "-C", str(consumer), "push", "origin", "master"], capture_output=True, text=True, env=env)

    commit(consumer, {"docs/notes.md": "prose\n"}, "docs only")
    clean = push()
    assert clean.returncode == 0, clean.stderr   # the pinned guard ran and said yes (a missing tool would exit non-zero)
    commit(consumer, {"agents/new.md": "rule\n"}, "undeclared finding path")
    refused = push()
    assert refused.returncode != 0 and "PUSH REFUSED" in refused.stderr and "agents/new.md" in refused.stderr, refused.stderr
    git(consumer, "commit", "--amend", "-m", "declared\n\nDoctrine-Export: none\n")
    allowed = push()
    assert allowed.returncode == 0, allowed.stderr


@pytest.mark.parametrize("tool_rel", ["tools/coordination/doctrine_outbox.py", None], ids=["stale-tool_rel", "no-tool_rel"])
def test_the_ref_check_accepts_a_pin_in_place_of_the_local_copy(tmp_path, capsys, tool_rel):
    consumer, _env, cfg_path = _pinned_consumer(tmp_path, tool_rel)
    ob = load_tool(cfg_path)
    ob.require_tool_at_ref(consumer, "master")   # no tool_rel file at the ref, and no raise
    assert ob.main(["--config", str(cfg_path), "--repo", str(consumer), "debt", "--ref", "master"]) == 0
    assert "TOOL_ABSENT_AT_REF" not in capsys.readouterr().err


def test_a_pinned_config_is_unknown_at_a_ref_without_the_pin(tmp_path):
    """The pin must be AT the ref: a ref that predates the runner, or whose pins file names no such tool, reads as
    TOOL_ABSENT_AT_REF (exit 2), never as 'no debt'."""
    consumer, _env, cfg_path = _pinned_consumer(tmp_path)
    ob = load_tool(cfg_path)
    with pytest.raises(ob.Unknown, match="TOOL_ABSENT_AT_REF.*pin-runner.py"):
        ob.require_tool_at_ref(consumer, "master~1")   # the init commit: config and README, no runner yet
    pins_path = consumer / "factory-pins" / "factory-pins.json"
    pins = json.loads(pins_path.read_text(encoding="utf-8"))
    pins["tools"] = {"other-tool": pins["tools"][PIN_NAME]}
    commit(consumer, {"factory-pins/factory-pins.json": json.dumps(pins)}, "re-pin something else\n\nDoctrine-Export: none\n")
    with pytest.raises(ob.Unknown, match=f"TOOL_ABSENT_AT_REF.*no pin named {PIN_NAME}"):
        ob.require_tool_at_ref(consumer, "master")


def test_a_pin_does_not_excuse_a_missing_outbox_directory(tmp_path):
    consumer, _env, cfg_path = _pinned_consumer(tmp_path)
    ob = load_tool(cfg_path)
    git(consumer, "rm", "-q", f"{OUTBOX_DIR}/README.md")
    git(consumer, "commit", "-m", "drop the outbox\n\nDoctrine-Export: none\n")
    with pytest.raises(ob.Unknown, match="TOOL_ABSENT_AT_REF"):
        ob.require_tool_at_ref(consumer, "master")


@pytest.mark.parametrize("override, offending", [
    ({"tool_pin": "not a pin name"}, "tool_pin"),
    ({"tool_pin": 7}, "tool_pin"),
    ({"tool_pin": ""}, "tool_rel"),   # no pin and (below) no tool_rel: the tool has no location
])
def test_config_needs_tool_rel_or_a_valid_tool_pin(override, offending):
    spec = importlib.util.spec_from_file_location("doctrine_outbox_pincfg", TOOL_SRC)
    fresh = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fresh)
    no_rel = {k: v for k, v in BUS_STYLE_CONFIG.items() if k != "tool_rel"}
    with pytest.raises(fresh.Refusal) as excinfo:
        fresh.configure({**no_rel, **override})
    assert excinfo.value.code == "CONFIG_INVALID" and offending in excinfo.value.detail
    fresh.configure({**no_rel, "tool_pin": PIN_NAME})                       # a pin alone is a complete tool location
    fresh.configure({**BUS_STYLE_CONFIG, "tool_pin": PIN_NAME})             # both: the pin wins, the copy is tolerated


def test_a_config_without_tool_pin_installs_the_byte_identical_local_copy_hook(ob, repo):
    """The default is unchanged: no `tool_pin` -> the guard runs `$REPO_ROOT/<tool_rel>` exactly as before."""
    assert ob.TOOL_PIN == ""
    assert ob.install_pre_push(repo) == "installed"
    hook = (repo / ".git" / "hooks" / "pre-push").read_text(encoding="utf-8")
    assert f'  "$OUTBOX_PY" "$REPO_ROOT/{TOOL_REL}" pre-push "$REPO_ROOT" "$@" < "$OUTBOX_STDIN" ||' in hook
    assert "pin-runner" not in hook and "DOCTRINE_OUTBOX_CONFIG" not in hook


def test_the_tool_names_no_project_host_or_state_directory():
    text = TOOL_SRC.read_text(encoding="utf-8").lower()
    needles = ("mlv", "bachelor", ".claude-state", "ultra", "magnus", "virtual-ten", "obabalola", "layi")
    assert len(needles) == 8   # the PR body says the grep covers eight; keep the two in step
    for needle in needles:
        assert needle not in text, f"{needle!r} is a project value; it belongs in the config"


def test_config_must_name_a_state_location(tmp_path):
    bad = {k: v for k, v in BUS_STYLE_CONFIG.items() if k != "state_dir"}
    path = tmp_path / "c.json"
    path.write_text(json.dumps(bad), encoding="utf-8")
    spec =importlib.util.spec_from_file_location("doctrine_outbox_nostate", TOOL_SRC)
    fresh = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fresh)
    with pytest.raises(fresh.Refusal) as excinfo:
        fresh.configure(fresh.load_config(path), path)
    assert excinfo.value.code == "CONFIG_INVALID" and "state_dir" in excinfo.value.detail


def test_config_refuses_an_unknown_key_and_a_bad_trailer_mode(tmp_path):
    spec = importlib.util.spec_from_file_location("doctrine_outbox_badcfg", TOOL_SRC)
    fresh = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fresh)
    typo = tmp_path / "typo.json"
    typo.write_text(json.dumps({**BUS_STYLE_CONFIG, "law4_extras": []}), encoding="utf-8")
    with pytest.raises(fresh.Refusal) as excinfo:
        fresh.load_config(typo)
    assert "law4_extras" in excinfo.value.detail
    with pytest.raises(fresh.Refusal) as excinfo:
        fresh.configure({**BUS_STYLE_CONFIG, "trailer_mode": "lenient"})
    assert excinfo.value.code == "CONFIG_INVALID"


@pytest.mark.parametrize("override, offending", [
    ({"outbox_dir": "../outside"}, "outbox_dir"),
    ({"outbox_dir": "doctrine-outbox/../.."}, "outbox_dir"),
    ({"outbox_dir": "./doctrine-outbox"}, "outbox_dir"),
    ({"sent_dir": ".."}, "sent_dir"),
    ({"law4_extra": [{"name": "x", "pattern": "y", "ignorecas": True}]}, "ignorecas"),
    ({"law4_extra": [{"name": "x", "pattern": "y", "ignorecase": "yes"}]}, "ignorecase"),
])
def test_config_refuses_a_dot_dot_directory_and_a_stray_law4_row_key(override, offending):
    """Iverson r1 improvements 1 and 2 (r1 :302, :274; CoS 6225387980): `..` matches the directory
    character class, and a misspelt row key silently turned a case-insensitive deny term case-sensitive."""
    spec = importlib.util.spec_from_file_location("doctrine_outbox_dotdot", TOOL_SRC)
    fresh = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fresh)
    with pytest.raises(fresh.Refusal) as excinfo:
        fresh.configure({**BUS_STYLE_CONFIG, **override})
    assert excinfo.value.code == "CONFIG_INVALID" and offending in excinfo.value.detail
    fresh.configure({**BUS_STYLE_CONFIG, "law4_extra": [{"name": "x", "pattern": "y", "ignorecase": True, "_note": "ok"}]})


def test_no_config_is_unknown_not_a_pass(tmp_path):
    lone = tmp_path / "lone"
    lone.mkdir()
    copy = lone / "doctrine_outbox.py"
    copy.write_bytes(TOOL_SRC.read_bytes())
    result = subprocess.run([sys.executable, "-I", str(copy), "check"], capture_output=True, text=True, cwd=lone)
    assert result.returncode == 2 and "CONFIG_ABSENT" in result.stderr


@pytest.mark.parametrize("config_text, offending", [
    (json.dumps({**BUS_STYLE_CONFIG, "law4_extras": []}), "law4_extras"),
    ("{not json", "JSONDecodeError"),
])
def test_a_broken_config_is_config_invalid_not_config_absent(tmp_path, config_text, offending):
    """A config that is there but wrong must not read as a missing one: the operator would go
    looking for a file that exists. The refusal names the offending key (or the parse error)."""
    lone = tmp_path / "lone"
    lone.mkdir()
    copy = lone / "doctrine_outbox.py"
    copy.write_bytes(TOOL_SRC.read_bytes())
    (lone / "doctrine-outbox.config.json").write_text(config_text, encoding="utf-8")
    result = subprocess.run([sys.executable, "-I", str(copy), "check"], capture_output=True, text=True, cwd=lone)
    assert result.returncode == 1, result.stderr
    assert "CONFIG_INVALID" in result.stderr and offending in result.stderr
    assert "CONFIG_ABSENT" not in result.stderr


def test_check_range_is_an_alias_with_the_configured_default_range(ob):
    parser = ob.build_parser()
    assert parser.parse_args(["check-range"]).rev_range == "origin/master..master"
    assert parser.parse_args(["check-commits"]).rev_range == "origin/master..master"


# ---------- install-hooks / session-start ----------

def test_install_hooks_is_idempotent(ob, repo, capsys):
    assert ob.main(["install-hooks", str(repo)]) == 0
    assert capsys.readouterr().out.strip() == "installed"
    hook = repo / ".git" / "hooks" / "pre-push"
    first = hook.read_text(encoding="utf-8")
    assert "# doctrine-outbox-guard" in first and TOOL_REL in first and "pre-push" in first
    assert ob.main(["install-hooks", str(repo)]) == 0
    assert capsys.readouterr().out.strip() == "present"
    assert hook.read_text(encoding="utf-8") == first


def test_install_hooks_puts_the_guard_ahead_of_an_lfs_layer(ob, repo):
    hook = repo / ".git" / "hooks" / "pre-push"
    hook.parent.mkdir(parents=True, exist_ok=True)
    hook.write_text("#!/bin/sh\nset -e\nREPO_ROOT=$(git rev-parse --show-toplevel)\ncommand -v git-lfs >/dev/null || exit 2\ngit lfs pre-push \"$@\"\n",
                    encoding="utf-8", newline="\n")
    assert ob.install_pre_push(repo) == "installed"
    text = hook.read_text(encoding="utf-8")
    assert text.index("doctrine-outbox-guard") < text.index("git lfs pre-push")


def test_install_hooks_sets_the_executable_bit(ob, repo, monkeypatch):
    """git skips a pre-push hook that is not executable, silently, on POSIX. The mode cannot be read
    back on Windows, so this pins the code path: install must chmod the hook with execute bits."""
    calls: list[tuple[Path, int]] = []
    real_chmod = os.chmod

    def recording_chmod(path, mode, *args, **kwargs):
        calls.append((Path(path), mode))
        return real_chmod(path, mode, *args, **kwargs)

    monkeypatch.setattr(os, "chmod", recording_chmod)
    ob.install_pre_push(repo)
    hook = repo / ".git" / "hooks" / "pre-push"
    assert any(p == hook and mode & 0o100 for p, mode in calls), f"no chmod with the owner execute bit on {hook}: {calls}"


@pytest.mark.skipif(os.name != "posix", reason="the executable bit is a POSIX file mode")
def test_installed_hook_is_executable_when_new_existing_and_already_guarded(ob, repo):
    hook = repo / ".git" / "hooks" / "pre-push"
    assert ob.install_pre_push(repo) == "installed"
    assert os.access(hook, os.X_OK)
    hook.chmod(0o644)   # what an install made before this fix left behind
    assert ob.install_pre_push(repo) == "present"
    assert os.access(hook, os.X_OK)
    hook.unlink()
    hook.write_text("#!/bin/sh\n", encoding="utf-8", newline="\n")
    hook.chmod(0o644)   # someone else's non-executable hook that we splice into
    assert ob.install_pre_push(repo) == "installed"
    assert os.access(hook, os.X_OK)


def test_installed_guard_hands_the_downstream_layer_the_bytes_git_sent(ob, repo, tmp_path):
    """git lfs pre-push reads the ref lines from stdin. The guard sits ahead of it and its python
    reads that stdin to the end, so without a restore the downstream layer gets EOF and LFS uploads
    nothing. A stand-in reader after the guard must receive exactly what git sent, and must not run
    at all when the guard refuses."""
    origin = tmp_path / "origin.git"
    subprocess.run(["git", "init", "-q", "--bare", "-b", "master", str(origin)], check=True, capture_output=True, text=True)
    git(repo, "remote", "add", "origin", str(origin))
    git(repo, "push", "-q", "origin", "master")
    base = git(repo, "rev-parse", "HEAD")
    hook = repo / ".git" / "hooks" / "pre-push"
    hook.write_text('#!/bin/sh\nset -e\nREPO_ROOT=$(git rev-parse --show-toplevel)\n'
                    'cat > "$DOWNSTREAM_OUT"   # git lfs pre-push stand-in\n', encoding="utf-8", newline="\n")
    assert ob.main(["install-hooks", str(repo)]) == 0
    text = hook.read_text(encoding="utf-8")
    assert text.index("doctrine-outbox-guard") < text.index("git lfs pre-push stand-in")
    seen = tmp_path / "downstream.bin"
    env = {**os.environ, "DOWNSTREAM_OUT": str(seen)}
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "undeclared")
    refused = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True, env=env)
    assert refused.returncode != 0 and "PUSH REFUSED" in refused.stderr
    assert not seen.exists(), "the downstream layer ran although the guard refused the push"
    git(repo, "commit", "--amend", "-m", "declared\n\nDoctrine-Export: none\n")
    head = git(repo, "rev-parse", "HEAD")
    allowed = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True, env=env)
    assert allowed.returncode == 0, allowed.stderr
    assert seen.read_bytes() == f"refs/heads/master {head} refs/heads/master {base}\n".encode()


def _guard_block(*, spool: bool, python_missing_passes: bool) -> str:
    """The guard snippet as an older release wrote it (no end marker): r1/r2 had no stdin spool and let a
    push through when python was missing; r3/r4 spooled stdin but still let that push through."""
    run = ('  "$OUTBOX_PY" "$REPO_ROOT/' + TOOL_REL + '" pre-push "$REPO_ROOT" "$@"'
           + (' < "$OUTBOX_STDIN" || { OUTBOX_RC=$?; rm -f "$OUTBOX_STDIN"; exit $OUTBOX_RC; }\n' if spool else ' || exit $?\n'))
    assert python_missing_passes
    return ("# doctrine-outbox-guard: findings reach the bus by file; a finding-path commit must declare.\n"
            'REPO_ROOT=${REPO_ROOT:-$(git rev-parse --show-toplevel)}\nOUTBOX_PY=\nfor cand in python3 python; do\n'
            '  if command -v "$cand" >/dev/null 2>&1 && "$cand" --version >/dev/null 2>&1; then OUTBOX_PY=$cand; break; fi\ndone\n'
            + ('OUTBOX_STDIN=$(mktemp 2>/dev/null) || OUTBOX_STDIN="${TMPDIR:-/tmp}/outbox-pre-push.$$"\ncat > "$OUTBOX_STDIN"\n' if spool else "")
            + 'if [ -n "$OUTBOX_PY" ]; then\n' + run + 'else\n'
            '  echo "doctrine-outbox: no python on PATH; the push guard did not run" >&2\nfi\n'
            + ('exec < "$OUTBOX_STDIN"\nrm -f "$OUTBOX_STDIN" 2>/dev/null || true\n' if spool else ""))


@pytest.mark.parametrize("spool", [False, True], ids=["r1-r2-guard", "r3-r4-guard"])
def test_install_hooks_replaces_an_older_guard_in_place_and_repairs_the_stdin_hand_off(ob, repo, tmp_path, spool):
    """r3 improvement 1 (CoS 6224591286, repeated 6225387980): a guard written before r3 swallows git's ref
    lines, and once install-hooks set its executable bit it started running. install-hooks must replace the
    old block (and only it) so the layer after the guard reads exactly what git sent."""
    origin = tmp_path / "origin.git"
    subprocess.run(["git", "init", "-q", "--bare", "-b", "master", str(origin)], check=True, capture_output=True, text=True)
    git(repo, "remote", "add", "origin", str(origin))
    git(repo, "push", "-q", "origin", "master")
    base = git(repo, "rev-parse", "HEAD")
    hook = repo / ".git" / "hooks" / "pre-push"
    before = "#!/bin/sh\nset -e\nREPO_ROOT=$(git rev-parse --show-toplevel)\n"
    after = 'cat > "$DOWNSTREAM_OUT"   # git lfs pre-push stand-in\n'
    hook.write_text(before + "\n" + _guard_block(spool=spool, python_missing_passes=True) + after, encoding="utf-8", newline="\n")
    assert ob.main(["install-hooks", str(repo)]) == 0
    text = hook.read_text(encoding="utf-8")
    assert text.count("# doctrine-outbox-guard:") == 1 and text.count("# end doctrine-outbox-guard") == 1
    # r7: the guard moves to the splice point (right after the shebang and `set -e`), so the REPO_ROOT line that
    # used to precede it now follows it. Every line around the guard is still there, in the same order.
    assert text.startswith("#!/bin/sh\nset -e\n") and text.endswith(after), "the lines around the guard were disturbed"
    assert text.index("# end doctrine-outbox-guard") < text.index("REPO_ROOT=$(git rev-parse --show-toplevel)\n\n" + after[:10])
    assert "the push guard did not run" not in text and "exec < \"$OUTBOX_STDIN\"" in text
    assert ob.install_pre_push(repo) == "present"
    seen = tmp_path / "downstream.bin"
    head = commit(repo, {"docs/notes.md": "prose\n"}, "docs only")
    pushed = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True,
                            env={**os.environ, "DOWNSTREAM_OUT": str(seen)})
    assert pushed.returncode == 0, pushed.stderr
    assert seen.read_bytes() == f"refs/heads/master {head} refs/heads/master {base}\n".encode()


def test_install_hooks_reports_repaired_and_refuses_a_block_it_cannot_place(ob, repo, capsys):
    hook = repo / ".git" / "hooks" / "pre-push"
    hook.parent.mkdir(parents=True, exist_ok=True)
    hook.write_text("#!/bin/sh\n\n" + _guard_block(spool=True, python_missing_passes=True), encoding="utf-8", newline="\n")
    assert ob.main(["install-hooks", str(repo)]) == 0
    assert capsys.readouterr().out.strip() == "repaired"
    odd = "#!/bin/sh\n# doctrine-outbox-guard: hand edited\nexit 0\n"
    hook.write_text(odd, encoding="utf-8", newline="\n")
    assert ob.main(["install-hooks", str(repo)]) == 1
    assert "HOOK_UNRECOGNISED" in capsys.readouterr().err
    assert hook.read_text(encoding="utf-8") == odd, "a block that could not be placed must not be rewritten"
    assert ob.main(["session-start", str(repo)]) == 0   # informational: never blocks a session start
    assert "pre-push guard: UNKNOWN" in capsys.readouterr().out


def test_installed_hook_refuses_the_push_when_no_python_is_on_path(ob, repo, tmp_path):
    """Iverson r1 improvement 3 (r1 :1799, CoS 6225387980): a host with no usable python used to print a
    warning and let the push through, so the guard failed open. A stub python that fails `--version`, first
    on PATH, stands in for a box without one."""
    origin = tmp_path / "origin.git"
    subprocess.run(["git", "init", "-q", "--bare", "-b", "master", str(origin)], check=True, capture_output=True, text=True)
    git(repo, "remote", "add", "origin", str(origin))
    git(repo, "push", "-q", "origin", "master")
    assert ob.main(["install-hooks", str(repo)]) == 0
    stubs = tmp_path / "stubs"
    stubs.mkdir()
    for name in ("python3", "python"):
        (stubs / name).write_text("#!/bin/sh\nexit 1\n", encoding="utf-8", newline="\n")
        (stubs / name).chmod(0o755)
    commit(repo, {"docs/notes.md": "prose\n"}, "docs only")
    env = {**os.environ, "PATH": str(stubs) + os.pathsep + os.environ["PATH"]}
    refused = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True, env=env)
    assert refused.returncode != 0 and "no python on PATH" in refused.stderr and "push refused" in refused.stderr, refused.stderr
    assert git(repo, "rev-parse", "origin/master") != git(repo, "rev-parse", "HEAD"), "the push went through without the guard"
    allowed = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True)
    assert allowed.returncode == 0, allowed.stderr   # the same hook with a working python passes the clean push


def test_install_hooks_works_from_a_linked_worktree(ob, repo, tmp_path):
    """In a linked worktree `.git` is a file and hooks live in the common dir."""
    linked = tmp_path / "linked"
    git(repo, "worktree", "add", "-q", "-b", "side", str(linked))
    assert ob.main(["install-hooks", str(linked)]) == 0
    assert (repo / ".git" / "hooks" / "pre-push").is_file()


def test_session_start_installs_the_guard_reports_debt_and_exits_zero(ob, repo, capsys):
    commit(repo, {f"{OUTBOX_DIR}/20261016-open-finding.md": item_text()}, "file a finding\n\nDoctrine-Export: outbox\n")
    assert ob.main(["session-start", str(repo)]) == 0
    out = capsys.readouterr().out
    assert "pre-push guard: installed" in out
    assert "1 unsent doctrine item(s)" in out and "20261016-open-finding.md" in out


def test_session_start_never_blocks_when_the_ref_lacks_the_tool(ob, tmp_path, capsys):
    bare_repo = tmp_path / "no-tool"
    bare_repo.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "master", str(bare_repo)], check=True, capture_output=True, text=True)
    commit(bare_repo, {"README.md": "x\n"}, "init")
    assert ob.main(["session-start", str(bare_repo)]) == 0
    out = capsys.readouterr().out
    assert "UNKNOWN" in out and "TOOL_ABSENT_AT_REF" in out


# ---------- check ----------

def test_check_passes_a_fresh_item_and_refuses_a_stale_one(ob, repo, capsys):
    commit(repo, {f"{OUTBOX_DIR}/20261016-fresh-finding.md": item_text()}, "fresh\n\nDoctrine-Export: outbox\n", env=dated(60))
    assert ob.main(["check", str(repo), "60"]) == 0
    capsys.readouterr()
    commit(repo, {f"{OUTBOX_DIR}/20261015-old-finding.md": item_text(body="### An older finding\nStill unsent.\n")},
           "old\n\nDoctrine-Export: outbox\n", env=dated(3 * 3600))
    assert ob.main(["check", str(repo), "60"]) == 1
    out = capsys.readouterr().out
    assert "REFUSED" in out and "20261015-old-finding.md" in out


def test_check_ignores_items_already_moved_to_the_sent_directory(ob, repo, capsys):
    commit(repo, {f"{OUTBOX_DIR}/sent/20261001-done-finding.md": item_text()}, "moved to sent\n\nDoctrine-Export: none\n", env=dated(5 * 3600))
    assert ob.main(["check", str(repo), "60"]) == 0
    assert "no unsent doctrine items" in capsys.readouterr().out


def test_check_is_unknown_when_the_ref_lacks_the_outbox(ob, tmp_path, capsys):
    other = tmp_path / "other"
    other.mkdir()
    subprocess.run(["git", "init", "-q", "-b", "master", str(other)], check=True, capture_output=True, text=True)
    commit(other, {"README.md": "x\n"}, "init")
    assert ob.main(["check", str(other)]) == 2
    assert "UNKNOWN" in capsys.readouterr().out


# ---------- pre-push ----------

def test_pre_push_refuses_a_finding_path_commit_without_a_trailer(ob, repo, monkeypatch, capsys):
    base = git(repo, "rev-parse", "HEAD")
    head = commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "touch a tool, say nothing")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base)) == 1
    err = capsys.readouterr().err
    assert "PUSH REFUSED" in err and "coordination/tools/other.py" in err


def test_pre_push_allows_an_explicit_none(ob, repo, monkeypatch):
    base = git(repo, "rev-parse", "HEAD")
    head = commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "touch a tool\n\nDoctrine-Export: none\n")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base)) == 0


def test_pre_push_ignores_a_commit_outside_the_finding_paths(ob, repo, monkeypatch):
    base = git(repo, "rev-parse", "HEAD")
    head = commit(repo, {"docs/notes.md": "prose\n"}, "docs only")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base)) == 0


def test_pre_push_ignores_a_push_to_another_branch(ob, repo, monkeypatch):
    base = git(repo, "rev-parse", "HEAD")
    head = commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "untrailered, but not headed for master")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base, remote_ref="refs/heads/feature")) == 0


def test_pre_push_ignores_a_branch_deletion(ob, repo, monkeypatch):
    assert run_pre_push(ob, repo, monkeypatch, push_line(ZEROS, git(repo, "rev-parse", "HEAD"))) == 0


def test_pre_push_judges_the_whole_history_of_a_new_remote_branch(ob, repo, monkeypatch, capsys):
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "history without a trailer")
    head = commit(repo, {"docs/notes.md": "prose\n"}, "later and clean")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head)) == 1
    assert "PUSH REFUSED" in capsys.readouterr().err


def test_pre_push_refuses_a_range_it_cannot_resolve(ob, repo, monkeypatch, capsys):
    head = git(repo, "rev-parse", "HEAD")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, "1" * 40)) == 1
    assert "cannot check" in capsys.readouterr().err


def test_bare_mode_refuses_a_trailer_that_is_not_exactly_none_or_outbox(ob, repo, monkeypatch, capsys):
    base = git(repo, "rev-parse", "HEAD")
    head = commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "touch\n\nDoctrine-Export: none because nothing to say\n")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base)) == 1
    assert "is not one of" in capsys.readouterr().err


def test_bare_outbox_trailer_needs_an_item_in_the_same_commit(ob, repo, monkeypatch, capsys):
    base = git(repo, "rev-parse", "HEAD")
    head = commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "declares but files nothing\n\nDoctrine-Export: outbox\n")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base)) == 1
    assert "declared-but-not-filed" in capsys.readouterr().err


def test_bare_outbox_trailer_with_a_valid_item_passes(ob, repo, monkeypatch):
    base = git(repo, "rev-parse", "HEAD")
    head = commit(repo, {"coordination/tools/other.py": "print(1)\n", f"{OUTBOX_DIR}/20261016-the-fix.md": item_text()},
                  "fix and file it\n\nDoctrine-Export: outbox\n")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base)) == 0


def test_bare_outbox_item_that_breaks_law4_is_refused_by_name(ob, repo, monkeypatch, capsys):
    base = git(repo, "rev-parse", "HEAD")
    head = commit(repo, {f"{OUTBOX_DIR}/20261016-leaky-item.md": item_text(body="### Leak\nsee coordination/lanes/x for the wire\n")},
                  "file it\n\nDoctrine-Export: outbox\n")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base)) == 1
    err = capsys.readouterr().err
    assert "lane wire path" in err and "coordination/lanes/x" not in err


def test_the_stewards_move_into_sent_is_not_validated_as_an_item(ob, repo, monkeypatch):
    """The steward's landing commit deletes the root item and adds it under sent/. Validating the
    deleted root path (or the sent copy) refused that commit on the reference's own first live drain."""
    commit(repo, {f"{OUTBOX_DIR}/20261016-the-fix.md": item_text()}, "file\n\nDoctrine-Export: outbox\n")
    base = git(repo, "rev-parse", "HEAD")
    (repo / OUTBOX_DIR / "sent").mkdir()
    git(repo, "mv", f"{OUTBOX_DIR}/20261016-the-fix.md", f"{OUTBOX_DIR}/sent/20261016-the-fix.md")
    git(repo, "commit", "-m", "landed on the bus\n\nDoctrine-Export: none\n")
    assert run_pre_push(ob, repo, monkeypatch, push_line(git(repo, "rev-parse", "HEAD"), base)) == 0


# ---------- check-range (legacy form) ----------

def test_check_range_legacy_form_takes_repo_then_range(ob, repo, capsys):
    base = git(repo, "rev-parse", "HEAD")
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "no trailer")
    assert ob.main(["check-range", str(repo), f"{base}..HEAD"]) == 1
    assert "carries no" in capsys.readouterr().err
    assert ob.main(["check-range", str(repo), f"{base}..{base}"]) == 0


# ---------- stop ----------

def test_stop_blocks_once_then_yields(ob, pushed_repo, monkeypatch, capsys):
    repo = pushed_repo
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "a recent commit with no trailer")
    monkeypatch.setattr(sys, "stdin", io.StringIO("{}"))
    assert ob.main(["stop", str(repo)]) == 0
    verdict = json.loads(capsys.readouterr().out)
    assert verdict["decision"] == "block" and "coordination/tools/other.py" in verdict["reason"]
    monkeypatch.setattr(sys, "stdin", io.StringIO(json.dumps({"stop_hook_active": True})))
    assert ob.main(["stop", str(repo)]) == 0
    assert capsys.readouterr().out == ""


def test_stop_is_silent_when_every_recent_commit_is_clean(ob, pushed_repo, monkeypatch, capsys):
    commit(pushed_repo, {"coordination/tools/other.py": "print(1)\n"}, "declared\n\nDoctrine-Export: none\n")
    monkeypatch.setattr(sys, "stdin", io.StringIO("{}"))
    assert ob.main(["stop", str(pushed_repo)]) == 0
    assert capsys.readouterr().out == ""


def test_stop_looks_back_24_hours_only(ob, pushed_repo, monkeypatch, capsys):
    commit(pushed_repo, {"coordination/tools/other.py": "print(1)\n"}, "an old commit with no trailer", env=dated(3 * 24 * 3600))
    monkeypatch.setattr(sys, "stdin", io.StringIO("{}"))
    assert ob.main(["stop", str(pushed_repo)]) == 0
    assert capsys.readouterr().out == ""


def test_stop_survives_an_unreadable_range(ob, pushed_repo, monkeypatch, capsys):
    git(pushed_repo, "branch", "-m", "trunk")
    monkeypatch.setattr(sys, "stdin", io.StringIO("{}"))
    assert ob.main(["stop", str(pushed_repo)]) == 0
    assert capsys.readouterr().out == ""


def test_stop_judges_only_commits_not_yet_on_the_remote(ob, pushed_repo, monkeypatch, capsys):
    """A commit already on the remote default ref cannot be fixed by the follow-up commit the nudge
    asks for, so it must not be judged; the commit still waiting to be pushed must be."""
    repo = pushed_repo
    commit(repo, {"coordination/tools/old.py": "print(1)\n"}, "pushed long ago, no trailer")
    git(repo, "push", "-q", "origin", "master")
    monkeypatch.setattr(sys, "stdin", io.StringIO("{}"))
    assert ob.main(["stop", str(repo)]) == 0
    assert capsys.readouterr().out == "", "an already-pushed commit was judged"
    commit(repo, {"coordination/tools/new.py": "print(2)\n"}, "not pushed yet, no trailer")
    monkeypatch.setattr(sys, "stdin", io.StringIO("{}"))
    assert ob.main(["stop", str(repo)]) == 0
    reason = json.loads(capsys.readouterr().out)["reason"]
    assert "coordination/tools/new.py" in reason and "coordination/tools/old.py" not in reason


def test_stop_ref_option_names_the_base_of_the_unpushed_range(ob, pushed_repo, monkeypatch, capsys):
    repo = pushed_repo
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "no trailer")
    monkeypatch.setattr(sys, "stdin", io.StringIO("{}"))
    assert ob.main(["stop", str(repo), "--ref", "HEAD"]) == 0     # HEAD..HEAD is empty
    assert capsys.readouterr().out == ""
    monkeypatch.setattr(sys, "stdin", io.StringIO("{}"))
    assert ob.main(["stop", str(repo), "--ref", "origin/master"]) == 0
    assert json.loads(capsys.readouterr().out)["decision"] == "block"


# ---------- end to end: the installed git hook, the real file, a real push ----------

def test_installed_hook_blocks_and_allows_a_real_push(ob, repo, tmp_path):
    """The shell snippet install-hooks writes runs the vendored file in the repo, which finds its own
    config at the repo root: a push of an undeclared finding-path commit is refused by git itself."""
    origin = tmp_path / "origin.git"
    subprocess.run(["git", "init", "-q", "--bare", "-b", "master", str(origin)], check=True, capture_output=True, text=True)
    git(repo, "remote", "add", "origin", str(origin))
    git(repo, "push", "-q", "origin", "master")   # before the guard exists
    assert ob.main(["install-hooks", str(repo)]) == 0
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "undeclared")
    refused = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True)
    assert refused.returncode != 0 and "PUSH REFUSED" in refused.stderr
    git(repo, "commit", "--amend", "-m", "declared\n\nDoctrine-Export: none\n")
    allowed = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True)
    assert allowed.returncode == 0, allowed.stderr


# ---------- r6: where the guard is spliced, the check argument, the cost of a new branch ----------

def _origin_with_master(repo: Path, tmp_path: Path) -> None:
    origin = tmp_path / "origin.git"
    subprocess.run(["git", "init", "-q", "--bare", "-b", "master", str(origin)], check=True, capture_output=True, text=True)
    git(repo, "remote", "add", "origin", str(origin))
    git(repo, "push", "-q", "origin", "master")


def test_install_splices_the_guard_ahead_of_a_hook_that_ends_in_exit_zero(ob, repo, tmp_path):
    """Dot / opus OUTBOX-HOOK-SPLICE-AFTER-EXIT-1: r1-r5 appended the guard at the end, so a hook that
    finishes with `exit 0` ended before it and every push went through unjudged."""
    _origin_with_master(repo, tmp_path)
    hook = repo / ".git" / "hooks" / "pre-push"
    hook.write_text("#!/bin/sh\nset -e\necho the-hooks-own-layer >&2\nexit 0\n", encoding="utf-8", newline="\n")
    assert ob.install_pre_push(repo) == "installed"
    text = hook.read_text(encoding="utf-8")
    assert text.startswith("#!/bin/sh\nset -e\n")
    assert text.index("doctrine-outbox-guard") < text.index("the-hooks-own-layer") < text.index("exit 0")
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "undeclared")
    refused = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True)
    assert refused.returncode != 0 and "PUSH REFUSED" in refused.stderr, refused.stderr
    assert "the-hooks-own-layer" not in refused.stderr, "the hook's own layer ran although the guard refused"
    git(repo, "commit", "--amend", "-m", "declared\n\nDoctrine-Export: none\n")
    allowed = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True)
    assert allowed.returncode == 0 and "the-hooks-own-layer" in allowed.stderr, allowed.stderr


def test_install_splices_the_guard_ahead_of_a_hook_that_execs_another_command(ob, repo, tmp_path):
    _origin_with_master(repo, tmp_path)
    base = git(repo, "rev-parse", "HEAD")
    hook = repo / ".git" / "hooks" / "pre-push"
    hook.write_text('#!/bin/sh\nexec cat > "$DOWNSTREAM_OUT"   # the next hook replaces this shell\n', encoding="utf-8", newline="\n")
    assert ob.install_pre_push(repo) == "installed"
    assert hook.read_text(encoding="utf-8").index("doctrine-outbox-guard") < hook.read_text(encoding="utf-8").index("exec cat")
    seen = tmp_path / "downstream.bin"
    env = {**os.environ, "DOWNSTREAM_OUT": str(seen)}
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "undeclared")
    refused = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True, env=env)
    assert refused.returncode != 0 and "PUSH REFUSED" in refused.stderr and not seen.exists()
    git(repo, "commit", "--amend", "-m", "declared\n\nDoctrine-Export: none\n")
    head = git(repo, "rev-parse", "HEAD")
    allowed = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True, env=env)
    assert allowed.returncode == 0, allowed.stderr
    assert seen.read_bytes() == f"refs/heads/master {head} refs/heads/master {base}\n".encode()


def test_install_refuses_a_guard_that_sits_after_a_terminating_exit_or_exec(ob, repo, capsys):
    """An older or current guard behind a top-level `exit`/`exec` is repaired: install-hooks moves it ahead of the terminator, prints `repaired`, leaves exactly one guard, and a second install prints `present`.
    A guard behind a terminator never runs, so install-hooks must not report `present` for it before the move.
    (The name predates the repair behaviour and is kept; a rename would read as a removed test.)"""
    hook = repo / ".git" / "hooks" / "pre-push"
    hook.parent.mkdir(parents=True, exist_ok=True)
    assert ob.install_pre_push(repo) == "installed"
    current = hook.read_text(encoding="utf-8")
    current_guard = current[current.index("# doctrine-outbox-guard"):]
    shapes = {
        "older guard after exit": "#!/bin/sh\nexit 0\n\n" + _guard_block(spool=True, python_missing_passes=True),
        "current guard after exit": "#!/bin/sh\nexit 0\n\n" + current_guard,
        "current guard after exec": "#!/bin/sh\nexec true\n\n" + current_guard,
    }
    for name, text in shapes.items():
        hook.write_text(text, encoding="utf-8", newline="\n")
        # r9 (CoS r7 improvement 1): a recognised guard behind an `exit`/`exec` is MOVED to the splice point, not
        # refused. r8 and earlier asserted exit code 1, HOOK_GUARD_UNREACHABLE on stderr and an untouched hook here.
        assert ob.main(["install-hooks", str(repo)]) == 0, name
        captured = capsys.readouterr()
        assert captured.out.strip() == "repaired" and "HOOK_GUARD_UNREACHABLE" not in captured.err, (name, captured)
        moved = hook.read_text(encoding="utf-8")
        assert moved != text and moved.count("# doctrine-outbox-guard:") == 1, f"{name}: the guard was not moved"
        assert moved.index("# doctrine-outbox-guard:") < re.search(r"^(exit|exec)\b", moved, re.MULTILINE).start(), name
        assert ob.install_pre_push(repo) == "present", name
    # `exec < file` only redirects and an indented `exit` is conditional: neither ends the hook.
    hook.write_text("#!/bin/sh\nif [ -n \"$SKIP_LAYER\" ]; then\n  exit 0\nfi\nexec 3>&1\n" + current_guard, encoding="utf-8", newline="\n")
    # r7: a guard behind real layers is no longer "present": it moves to the splice point ("repaired"), after
    # which a second install finds it where it belongs.
    assert ob.install_pre_push(repo) == "repaired"
    assert ob.install_pre_push(repo) == "present"


def test_check_with_a_non_integer_age_is_a_usage_error_not_a_traceback(ob, repo, capsys):
    """OUTBOX-CHECK-ARG-PARSE-1: `check REPO soon` died in int() with a traceback."""
    assert ob.main(["check", str(repo), "soon"]) == 2
    captured = capsys.readouterr()
    assert "usage: check" in captured.err and "'soon'" in captured.err and "Traceback" not in captured.err
    assert captured.out == "", "a usage error must not print a debt verdict"
    run = subprocess.run([sys.executable, str(repo / TOOL_REL), "--config", str(repo / "doctrine-outbox.config.json"),
                          "check", str(repo), "1.5"], capture_output=True, text=True)
    assert run.returncode == 2 and "Traceback" not in run.stderr and "usage: check" in run.stderr, run.stderr


@pytest.mark.parametrize("set_head", [True, False], ids=["origin-HEAD-set", "origin-HEAD-absent"])
def test_pre_push_of_a_new_branch_judges_only_what_is_not_on_the_remote_default(tmp_path, pushed_repo, monkeypatch, capsys, set_head):
    """OUTBOX-PREPUSH-NEW-BRANCH-COST-1: a push that creates a branch used to re-judge the whole history.
    The old undeclared commit is already on origin/master, so it is not this push's business; a bad
    commit made on the new branch is."""
    cfg = tmp_path / "new-branch.config.json"
    cfg.write_text(json.dumps({**BUS_STYLE_CONFIG, "pre_push_refs": ["refs/heads/master", "refs/heads/feature"]}), encoding="utf-8")
    mod = load_tool(cfg)
    repo = pushed_repo
    commit(repo, {"coordination/tools/old.py": "print(1)\n"}, "on the default branch long ago, no trailer")
    git(repo, "push", "-q", "origin", "master")
    if set_head:
        git(repo, "remote", "set-head", "origin", "master")
    git(repo, "checkout", "-q", "-b", "feature")
    clean = commit(repo, {"docs/notes.md": "prose\n"}, "clean on the branch")
    new_branch = lambda sha: f"refs/heads/feature {sha} refs/heads/feature {ZEROS}\n"   # noqa: E731
    assert run_pre_push(mod, repo, monkeypatch, new_branch(clean)) == 0, capsys.readouterr().err
    bad = commit(repo, {"coordination/tools/new.py": "print(2)\n"}, "on the branch, no trailer")
    assert run_pre_push(mod, repo, monkeypatch, new_branch(bad)) == 1
    err = capsys.readouterr().err
    assert "coordination/tools/new.py" in err and "coordination/tools/old.py" not in err
    # No remote default branch to measure from (the push names a remote this clone has never fetched):
    # fall back to the whole history rather than guess a base.
    monkeypatch.setattr(sys, "stdin", io.StringIO(new_branch(clean)))
    assert mod.main(["pre-push", str(repo), "elsewhere", "https://example.invalid/x.git"]) == 1
    assert "coordination/tools/old.py" in capsys.readouterr().err


# ---------- r7: a repaired guard moves to the splice point; outcome x hostile shape ----------

STDIN_READER_LAYER = "while read lref lsha rref rsha; do :; done\necho the-hooks-own-layer >&2\n"


def _push_undeclared(repo: Path) -> subprocess.CompletedProcess:
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "undeclared")
    return subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True)


def test_repair_moves_an_older_guard_ahead_of_a_layer_that_reads_the_ref_lines(ob, repo, tmp_path):
    """CoS r6 improvement 1 (comment 6226980669): repair replaced an r4 guard where it stood, at the end, so a
    project layer that reads git's ref lines from stdin ahead of it left the guard an empty stream and every
    push went through. A recognised older block moves to the splice point a fresh install uses."""
    _origin_with_master(repo, tmp_path)
    hook = repo / ".git" / "hooks" / "pre-push"
    hook.write_text("#!/bin/sh\nset -e\n" + STDIN_READER_LAYER + "\n" + _guard_block(spool=True, python_missing_passes=True),
                    encoding="utf-8", newline="\n")
    assert ob.install_pre_push(repo) == "repaired"
    text = hook.read_text(encoding="utf-8")
    assert text.startswith("#!/bin/sh\nset -e\n")
    assert text.count("# doctrine-outbox-guard:") == 1 and "the push guard did not run" not in text
    refused = _push_undeclared(repo)   # behaviour first: on b5310592 this push is ALLOWED (returncode 0)
    assert refused.returncode != 0 and "PUSH REFUSED" in refused.stderr, f"undeclared push was allowed: {refused.returncode} {refused.stderr}"
    assert "the-hooks-own-layer" not in refused.stderr, "the hook's own layer ran although the guard refused"
    assert text.index("doctrine-outbox-guard") < text.index("while read lref"), "the repaired guard still sits behind the stdin reader"
    assert ob.install_pre_push(repo) == "present"


def test_repair_moves_an_older_guard_that_sits_after_a_top_level_exit(ob, repo, tmp_path):
    """CoS r7 improvement 1 (comment 6227688765): r1-r4 appended the guard at the end, so every project hook that
    ends in `exit 0` holds a dead older guard. Repair used to refuse that one population (the pre-move check on
    the OLD position); it now moves the block ahead of the exit, and the check on the NEW index stays."""
    _origin_with_master(repo, tmp_path)
    hook = repo / ".git" / "hooks" / "pre-push"
    # The CoS repro: hook body `echo L; exit 0`, then an r4 install (guard appended at the end).
    hook.write_text("#!/bin/sh\necho L\nexit 0\n\n" + _guard_block(spool=True, python_missing_passes=True),
                    encoding="utf-8", newline="\n")
    assert ob.install_pre_push(repo) == "repaired"   # on 87569086 this raised HOOK_GUARD_UNREACHABLE
    text = hook.read_text(encoding="utf-8")
    assert text.count("# doctrine-outbox-guard:") == 1 and "the push guard did not run" not in text
    assert text.index("doctrine-outbox-guard") < text.index("echo L") < text.index("exit 0"), "the guard is still behind the exit"
    refused = _push_undeclared(repo)
    assert refused.returncode != 0 and "PUSH REFUSED" in refused.stderr, f"undeclared push was allowed: {refused.returncode} {refused.stderr}"
    assert ob.install_pre_push(repo) == "present"


_HOSTILE_SHAPES = {
    "ends-in-exit-0": "echo the-hooks-own-layer >&2\nexit 0\n",
    "execs-another-hook": 'exec cat > "$DOWNSTREAM_OUT"\n',
    "stdin-reading-layer": STDIN_READER_LAYER,
}


def _outcome_hook(kind: str, shape_body: str, ob, repo: Path) -> tuple[str, str]:
    """(hook text, expected install outcome when the install is not refused) for an install outcome built
    over a hostile hook shape."""
    head = "#!/bin/sh\nset -e\n"
    if kind == "installed":
        return head + shape_body, "installed"
    if kind == "repaired":
        return head + shape_body + "\n" + _guard_block(spool=True, python_missing_passes=True), "repaired"
    if kind == "present":
        hook = repo / ".git" / "hooks" / "pre-push"
        hook.write_text(head + shape_body, encoding="utf-8", newline="\n")
        assert ob.install_pre_push(repo) == "installed"
        return hook.read_text(encoding="utf-8"), "present"
    if kind == "edited-block":
        # r9: a block someone edited by hand: the marker is there, but there is no end marker and no known older
        # shape, so its extent cannot be told. The one kind that stays refused (see _CELL_REFUSAL_REASON).
        return (head + shape_body + "\n# doctrine-outbox-guard: findings reach the bus by file; a finding-path commit must declare.\n"
                "echo edited-by-the-owner >&2\n"), "refused"
    # A CURRENT guard appended behind the shape: it is no more reachable than an old one.
    hook = repo / ".git" / "hooks" / "pre-push"
    hook.write_text(head, encoding="utf-8", newline="\n")
    assert ob.install_pre_push(repo) == "installed"
    current = hook.read_text(encoding="utf-8")
    return head + shape_body + "\n" + current[current.index("# doctrine-outbox-guard"):], "repaired"


_MATRIX_KINDS = ["installed", "repaired", "present", "current-guard-appended", "edited-block"]
# r9 (CoS r7 improvement 2, ACK 6227942977): ONE pinned outcome per cell. r7 and r8 accepted any refusal in any
# cell, so a safe repair that regressed into a refusal still passed (repaired x ends-in-exit-0 did exactly that
# until r9). A pin is "installed" / "repaired" / "present", or ("refused", CODE).
_CELL_PINS = {
    **{("installed", s): "installed" for s in _HOSTILE_SHAPES},              # fresh install: the guard goes ahead of every layer
    **{("repaired", s): "repaired" for s in _HOSTILE_SHAPES},                # an r4 block is moved to the splice point
    **{("present", s): "present" for s in _HOSTILE_SHAPES},                  # the install above is already at the splice point
    **{("current-guard-appended", s): "repaired" for s in _HOSTILE_SHAPES},  # a current block behind the layers is moved too
    **{("edited-block", s): ("refused", "HOOK_UNRECOGNISED") for s in _HOSTILE_SHAPES},
}
# Every refused cell carries the written reason a move is not safe there (the CoS prevention check).
_CELL_REFUSAL_REASON = {
    "edited-block": "the block has a marker but no end marker and no known older shape, so where it ends cannot be proved; "
                    "moving it would cut into the owner's own lines of the hook, and leaving it would report a dead guard as live",
}


def _check_matrix_cell(ob, repo: Path, tmp_path: Path, capsys, kind: str, shape: str, pin) -> None:
    """Run install-hooks over one (kind, shape) cell and assert the cell's outcome equals `pin` exactly."""
    _origin_with_master(repo, tmp_path)
    hook = repo / ".git" / "hooks" / "pre-push"
    text, _unused = _outcome_hook(kind, _HOSTILE_SHAPES[shape], ob, repo)
    hook.write_text(text, encoding="utf-8", newline="\n")
    capsys.readouterr()
    rc = ob.main(["install-hooks", str(repo)])
    out = capsys.readouterr()
    if isinstance(pin, tuple):
        code = pin[1]
        assert rc != 0 and code in out.err, f"{kind}/{shape}: pinned as refused with {code}, got rc={rc} out={out.out!r} err={out.err!r}"
        assert hook.read_text(encoding="utf-8") == text, "a refused install must not rewrite the hook"
        return
    assert rc == 0 and out.out.strip() == pin, f"{kind}/{shape}: pinned as {pin!r}, got rc={rc} out={out.out!r} err={out.err!r}"
    assert hook.read_text(encoding="utf-8").count("# doctrine-outbox-guard:") == 1
    seen = tmp_path / "downstream.bin"
    commit(repo, {"coordination/tools/other.py": "print(1)\n"}, "undeclared")
    refused = subprocess.run(["git", "-C", str(repo), "push", "origin", "master"], capture_output=True, text=True,
                             env={**os.environ, "DOWNSTREAM_OUT": str(seen)})
    assert refused.returncode != 0 and "PUSH REFUSED" in refused.stderr, f"{kind}/{shape}: the guard is dead: {refused.stderr}"
    assert not seen.exists() and "the-hooks-own-layer" not in refused.stderr


@pytest.mark.parametrize("kind", _MATRIX_KINDS)
@pytest.mark.parametrize("shape", sorted(_HOSTILE_SHAPES))
def test_no_install_outcome_leaves_a_dead_guard_behind_a_hostile_hook_shape(ob, repo, tmp_path, capsys, kind, shape):
    """CoS r6 prevention check, r9 form: every install outcome over every hostile hook shape matches ONE pinned
    outcome. "installed", "repaired" or "present" must leave a guard that refuses an undeclared push; a pinned
    refusal must name its code and leave the hook untouched. A cell that drifts from its pin fails."""
    _check_matrix_cell(ob, repo, tmp_path, capsys, kind, shape, _CELL_PINS[(kind, shape)])


def test_every_matrix_cell_has_exactly_one_pin_and_every_refused_cell_has_a_written_reason():
    cells = {(k, s) for k in _MATRIX_KINDS for s in _HOSTILE_SHAPES}
    assert set(_CELL_PINS) == cells, "a cell has no pin, or a pin names no cell"
    for (kind, shape), pin in _CELL_PINS.items():
        if isinstance(pin, tuple):
            assert pin[0] == "refused" and re.fullmatch(r"HOOK_[A-Z_]+", pin[1]), (kind, shape, pin)
            assert len(_CELL_REFUSAL_REASON.get(kind, "")) > 40, f"refused cell {kind}/{shape} carries no written reason a move is unsafe"
        else:
            assert pin in ("installed", "repaired", "present"), (kind, shape, pin)


def test_flipping_a_cells_pin_turns_the_matrix_red(ob, repo, tmp_path, capsys):
    """r9 improvement 2: the repaired x ends-in-exit-0 cell is `repaired`. Pinned as a refusal (what r7 and r8 let
    pass) or as `installed`, the same cell must FAIL; the correct pin must pass."""
    scratch = tmp_path / "flip"
    scratch.mkdir()
    for wrong in (("refused", "HOOK_GUARD_UNREACHABLE"), "installed", "present"):
        with pytest.raises(AssertionError):
            _check_matrix_cell(ob, repo, scratch, capsys, "repaired", "ends-in-exit-0", wrong)
        git(repo, "remote", "remove", "origin")   # each call adds the scratch origin again
    _check_matrix_cell(ob, repo, scratch, capsys, "repaired", "ends-in-exit-0", "repaired")


# ---------- r8: the new-branch base comes only from a ref the hook guards ----------

def _diverged_remote(repo: Path, guarded_branch: str, publish_guarded: bool) -> tuple[str, str]:
    """`pushed_repo` plus: the guarded branch (one commit past the root), an unguarded origin/master that has
    moved on, and an unguarded origin/topic. Returns (guarded tip, local sha of a new branch cut from that tip
    with one more commit). The two merge-bases differ, so a wrong base shows as a different sha."""
    root = git(repo, "rev-parse", "HEAD")
    git(repo, "checkout", "-q", "-b", guarded_branch, root)
    tip = commit(repo, {"docs/guarded.md": "prose\n"}, "on the guarded branch")
    if publish_guarded:
        git(repo, "push", "-q", "origin", f"{guarded_branch}:refs/heads/{guarded_branch}")
    git(repo, "push", "-q", "origin", f"{root}:refs/heads/topic")
    git(repo, "checkout", "-q", "master")
    commit(repo, {"coordination/tools/old.py": "print(1)\n"}, "on master long ago, no trailer")
    git(repo, "push", "-q", "origin", "master")
    git(repo, "checkout", "-q", "-b", "feature", tip)
    return tip, commit(repo, {"docs/notes.md": "more prose\n"}, "on the new branch")


@pytest.mark.parametrize("guarded_branch,publish_guarded,set_head,expect_guarded_tip", [
    ("release", False, False, False),       # guarded branch absent on the remote; unguarded origin/master must not stand in
    ("release/1.0", True, False, True),     # a branch name with a slash is the whole name after refs/heads/
    ("release", False, True, False),        # origin/HEAD -> origin/master is a ref the hook never judged
], ids=["unguarded-master-never-picked", "slash-branch-keeps-its-whole-name", "unguarded-origin-HEAD-never-picked"])
def test_new_branch_base_comes_only_from_a_guarded_ref(tmp_path, pushed_repo, guarded_branch, publish_guarded, set_head, expect_guarded_tip):
    """Iverson advisory on b5310592 (comment 6227229808, ACK 6227530991): _remote_default_base fell back to
    origin/master and origin/main by name and read the name after the LAST slash, so the base could be a ref
    the hook never judged. A base it cannot prove is None (walk everything)."""
    cfg = tmp_path / "base-ref.config.json"
    cfg.write_text(json.dumps({**BUS_STYLE_CONFIG, "pre_push_refs": [f"refs/heads/{guarded_branch}"]}), encoding="utf-8")
    mod = load_tool(cfg)
    repo = pushed_repo
    tip, local = _diverged_remote(repo, guarded_branch, publish_guarded)
    if set_head:
        git(repo, "remote", "set-head", "origin", "master")
    base = mod._remote_default_base(repo, "origin", local)
    assert base == (tip if expect_guarded_tip else None), (base, tip)
    assert base != git(repo, "merge-base", "refs/remotes/origin/master", local)


def test_new_branch_push_with_no_guarded_base_judges_the_whole_history(tmp_path, pushed_repo, monkeypatch, capsys):
    """The behaviour behind the unit rows: with origin/master unguarded and the guarded branch not yet on the
    remote, the old undeclared commit on origin/master is judged, not skipped."""
    cfg = tmp_path / "base-ref-push.config.json"
    cfg.write_text(json.dumps({**BUS_STYLE_CONFIG, "pre_push_refs": ["refs/heads/release"]}), encoding="utf-8")
    mod = load_tool(cfg)
    repo = pushed_repo
    _diverged_remote(repo, "release", publish_guarded=False)
    git(repo, "checkout", "-q", "-B", "release", "master")   # cut from the unguarded master, old.py in its history
    local = commit(repo, {"docs/notes.md": "more prose\n"}, "on the new guarded branch")
    line = f"refs/heads/release {local} refs/heads/release {ZEROS}\n"
    assert run_pre_push(mod, repo, monkeypatch, line) == 1
    assert "coordination/tools/old.py" in capsys.readouterr().err


# ---------- a SENT item is never edited (OUTBOX-SENT-CARD-NEVER-EDITED-1) ----------
# The idempotency key is sha256(source_commit, target, body). An item whose key the sent ledger already records and
# whose body then changes gets a NEW key, so the next drain publishes it a second time (sent.jsonl rows 70/72, #533's
# route-exercise card). The ledger is untracked and lives only on the board, so hosted CI has none: that case is the typed
# skip `sent-ledger-absent`, never a quiet pass.

SENT_ITEM = f"{OUTBOX_DIR}/20261016-the-fix.md"


def _record_sent(ob, repo: Path, ledger: Path, item_rel: str = SENT_ITEM, text: str | None = None) -> str:
    """Commit the item, then write the ledger row a drain would have written for it; returns that key."""
    commit(repo, {item_rel: text or item_text()}, "file it\n\nDoctrine-Export: outbox\n")
    item = ob.parse_item((repo / item_rel).read_text(encoding="utf-8"))
    key = ob.idempotency_key(git(repo, "log", "--diff-filter=A", "--format=%H", "-n", "1", "--", item_rel),
                             item["meta"]["target"], item["body"])
    ledger.parent.mkdir(parents=True, exist_ok=True)
    ledger.write_text(json.dumps({"key": key, "item": Path(item_rel).stem}) + "\n", encoding="utf-8")
    return key


def _check_commits(ob, repo: Path, base: str, ledger: Path | None) -> int:
    extra = ["--ledger", str(ledger)] if ledger is not None else []
    return ob.main(["check-commits", str(repo), f"{base}..HEAD", *extra])


def test_a_commit_that_edits_a_sent_item_is_refused_by_name_and_key(ob, repo, tmp_path, capsys):
    ledger = tmp_path / "sent.jsonl"
    key = _record_sent(ob, repo, ledger)
    base = git(repo, "rev-parse", "HEAD")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nWhat happened and a different fix.\n")},
           "edit the sent card\n\nDoctrine-Export: none\n")
    assert _check_commits(ob, repo, base, ledger) == 1
    assert f"SENT_ITEM_EDITED {SENT_ITEM} key={key}" in capsys.readouterr().err


def test_pre_push_refuses_a_sent_item_edit_from_the_default_ledger(ob, repo, monkeypatch, capsys):
    key = _record_sent(ob, repo, repo / ob.LEDGER_REL)
    base = git(repo, "rev-parse", "HEAD")
    head = commit(repo, {SENT_ITEM: item_text(body="### A finding\nEdited after it was sent.\n")}, "edit\n\nDoctrine-Export: none\n")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base)) == 1
    assert f"SENT_ITEM_EDITED {SENT_ITEM} key={key}" in capsys.readouterr().err


def test_a_new_item_that_names_the_sent_one_as_superseded_allows_the_edit(ob, repo, tmp_path):
    ledger = tmp_path / "sent.jsonl"
    _record_sent(ob, repo, ledger)
    base = git(repo, "rev-parse", "HEAD")
    successor = item_text(body=f"### The successor\nsupersedes: {SENT_ITEM} (its wording)\n")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nReworded.\n"), f"{OUTBOX_DIR}/20261022-the-successor.md": successor},
           "supersede it\n\nDoctrine-Export: outbox\n")
    assert _check_commits(ob, repo, base, ledger) == 0


def test_a_new_item_that_does_not_name_the_sent_one_does_not_excuse_the_edit(ob, repo, tmp_path, capsys):
    ledger = tmp_path / "sent.jsonl"
    key = _record_sent(ob, repo, ledger)
    base = git(repo, "rev-parse", "HEAD")
    unrelated = item_text(body="### Unrelated\nsupersedes: 20260101-some-other-card.md\nA note that mentions the-fix in passing.\n")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nReworded.\n"), f"{OUTBOX_DIR}/20261022-unrelated.md": unrelated},
           "edit with an unrelated card\n\nDoctrine-Export: outbox\n")
    assert _check_commits(ob, repo, base, ledger) == 1
    assert f"SENT_ITEM_EDITED {SENT_ITEM} key={key}" in capsys.readouterr().err


def test_editing_an_unsent_item_is_allowed(ob, repo, tmp_path):
    ledger = tmp_path / "sent.jsonl"
    commit(repo, {SENT_ITEM: item_text()}, "file it\n\nDoctrine-Export: outbox\n")
    ledger.write_text(json.dumps({"key": "0123456789abcdef"}) + "\n", encoding="utf-8")   # a row for some other item
    base = git(repo, "rev-parse", "HEAD")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nStill in the outbox, so still editable.\n")}, "edit\n\nDoctrine-Export: none\n")
    assert _check_commits(ob, repo, base, ledger) == 0


def test_an_edit_that_leaves_the_key_unchanged_is_allowed(ob, repo, tmp_path):
    """The key covers source_commit, target and body; front matter beyond those does not move it, so nothing republishes."""
    ledger = tmp_path / "sent.jsonl"
    _record_sent(ob, repo, ledger)
    base = git(repo, "rev-parse", "HEAD")
    kept = item_text().replace("law4: attested\n", "law4: attested\nnote: front matter only\n")
    commit(repo, {SENT_ITEM: kept}, "touch the front matter\n\nDoctrine-Export: none\n")
    assert _check_commits(ob, repo, base, ledger) == 0


def test_no_sent_ledger_is_a_typed_skip_not_a_pass(ob, repo, tmp_path, capsys):
    """Hosted CI has no ledger. The result must say it did not look, and must not say OK."""
    commit(repo, {SENT_ITEM: item_text()}, "file it\n\nDoctrine-Export: outbox\n")
    base = git(repo, "rev-parse", "HEAD")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nEdited.\n")}, "edit\n\nDoctrine-Export: none\n")
    missing = tmp_path / "no-such-ledger.jsonl"
    for ledger in (None, missing):
        assert _check_commits(ob, repo, base, ledger) == 0
        out = capsys.readouterr().out
        assert "sent-ledger-absent" in out and "SKIPPED" in out and "trailers only" in out, out
        assert "check-commits OK" not in out, out


def test_a_linked_worktree_finds_the_ledger_in_the_main_checkout(ob, repo, tmp_path, capsys):
    """Lanes work in worktrees, where the untracked ledger is not; the default looks in the checkout that owns the git dir."""
    key = _record_sent(ob, repo, repo / ob.LEDGER_REL)
    lane = tmp_path / "lane"
    git(repo, "worktree", "add", "-q", "-b", "lane", str(lane))
    base = git(lane, "rev-parse", "HEAD")
    commit(lane, {SENT_ITEM: item_text(body="### A finding\nEdited in a lane.\n")}, "edit\n\nDoctrine-Export: none\n")
    assert not (lane / ob.LEDGER_REL).exists()
    assert _check_commits(ob, lane, base, None) == 1
    assert f"SENT_ITEM_EDITED {SENT_ITEM} key={key}" in capsys.readouterr().err


# ---- the `supersedes:` exception names the sent item by a COMPLETE token (OUTBOX-SUPERSEDES-MATCH-EXACT-1) ----
# A substring test let `example-10` and `example-1-followup` excuse an edit to `example-1`.

SENT_CARD = f"{OUTBOX_DIR}/20261016-example-1.md"
SENT_CARD_ID = "fixture/example-1"


def _edit_sent_card_with_successor(ob, repo: Path, tmp_path: Path, supersedes_value: str) -> tuple[int, str, str]:
    """Send the card `## fixture/example-1`, then edit it in a commit that also adds a card whose `supersedes:` line
    says `supersedes_value`; returns (check-commits exit code, the sent key, the card's stem)."""
    ledger = tmp_path / "sent.jsonl"
    key = _record_sent(ob, repo, ledger, SENT_CARD, item_text(ob.CARDS_TARGET, f"## {SENT_CARD_ID}\nWhat was sent.\n"))
    base = git(repo, "rev-parse", "HEAD")
    successor = item_text(ob.CARDS_TARGET, f"## fixture/successor-9\nsupersedes: {supersedes_value}\nWhy.\n")
    commit(repo, {SENT_CARD: item_text(ob.CARDS_TARGET, f"## {SENT_CARD_ID}\nWhat was sent, reworded.\n"),
                  f"{OUTBOX_DIR}/20261022-successor-9.md": successor},
           "supersede it\n\nDoctrine-Export: outbox\n")
    return _check_commits(ob, repo, base, ledger), key, "20261016-example-1"


@pytest.mark.parametrize("value", [
    "fixture/example-10",                          # card id that merely starts with the sent id
    "fixture/example-1-followup",
    "20261016-example-10",                         # file stem that merely starts with the sent stem
    "20261016-example-1-followup",                 # a different file whose stem extends the sent one
    "20261016-example-1-followup.md",
    "coordination/doctrine-outbox/20261016-example-10.md",
    "xfixture/example-1",                          # ends with the sent id
    "pre-20261016-example-1",                      # ends with the sent stem
])
def test_a_supersedes_naming_a_longer_or_different_token_does_not_excuse_the_edit(ob, repo, tmp_path, capsys, value):
    code, key, _stem = _edit_sent_card_with_successor(ob, repo, tmp_path, value)
    assert code == 1
    assert f"SENT_ITEM_EDITED {SENT_CARD} key={key}" in capsys.readouterr().err


def test_a_supersedes_naming_the_key_plus_extra_characters_does_not_excuse_the_edit(ob, repo, tmp_path, capsys):
    ledger = tmp_path / "sent.jsonl"
    key = _record_sent(ob, repo, ledger, SENT_CARD, item_text(ob.CARDS_TARGET, f"## {SENT_CARD_ID}\nWhat was sent.\n"))
    base = git(repo, "rev-parse", "HEAD")
    successor = item_text(ob.CARDS_TARGET, f"## fixture/successor-9\nsupersedes: {key}0\nWhy.\n")
    commit(repo, {SENT_CARD: item_text(ob.CARDS_TARGET, f"## {SENT_CARD_ID}\nReworded.\n"),
                  f"{OUTBOX_DIR}/20261022-successor-9.md": successor}, "supersede it\n\nDoctrine-Export: outbox\n")
    assert _check_commits(ob, repo, base, ledger) == 1
    assert f"SENT_ITEM_EDITED {SENT_CARD} key={key}" in capsys.readouterr().err


@pytest.mark.parametrize("form", ["stem", "stem.md", "path", "card-id", "key", "wrapped-card-id", "list"])
def test_a_supersedes_naming_the_sent_item_exactly_by_each_accepted_form_allows_the_edit(ob, repo, tmp_path, form):
    """File stem, card id and key are the three accepted names; each may be wrapped in markup or sit in a list."""
    ledger = tmp_path / "sent.jsonl"
    key = _record_sent(ob, repo, ledger, SENT_CARD, item_text(ob.CARDS_TARGET, f"## {SENT_CARD_ID}\nWhat was sent.\n"))
    value = {"stem": "20261016-example-1", "stem.md": "20261016-example-1.md", "path": SENT_CARD,
             "card-id": SENT_CARD_ID, "key": key, "wrapped-card-id": f"(`{SENT_CARD_ID}`, reworded)",
             "list": f"20260101-other.md, {SENT_CARD_ID}; fixture/example-10"}[form]
    base = git(repo, "rev-parse", "HEAD")
    successor = item_text(ob.CARDS_TARGET, f"## fixture/successor-9\nsupersedes: {value}\nWhy.\n")
    commit(repo, {SENT_CARD: item_text(ob.CARDS_TARGET, f"## {SENT_CARD_ID}\nReworded.\n"),
                  f"{OUTBOX_DIR}/20261022-successor-9.md": successor}, "supersede it\n\nDoctrine-Export: outbox\n")
    assert _check_commits(ob, repo, base, ledger) == 0


def test_a_ledger_with_no_rows_is_a_typed_skip_not_a_pass(ob, repo, tmp_path, capsys):
    """A ledger that exists but holds no row at all (empty, blank lines) cannot say what was sent: the check did not run."""
    commit(repo, {SENT_ITEM: item_text()}, "file it\n\nDoctrine-Export: outbox\n")
    base = git(repo, "rev-parse", "HEAD")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nEdited.\n")}, "edit\n\nDoctrine-Export: none\n")
    for n, content in enumerate(("", "\n\n")):
        ledger = tmp_path / f"unreadable-{n}.jsonl"
        ledger.write_text(content, encoding="utf-8")
        assert _check_commits(ob, repo, base, ledger) == 0
        out = capsys.readouterr().out
        assert "sent-ledger-unreadable" in out and "SKIPPED" in out and "trailers only" in out, (content, out)
        assert "check-commits OK" not in out, (content, out)


# ---- the sent-ledger read fails CLOSED (OUTBOX-SENT-GUARD-LEDGER-READ-HARDENING-1) ----
# A ledger the guard cannot open or decode, or one with rows it cannot use, must not let a range pass: the guard exists
# to stop a republish, so "could not look" and "looked at part of it" are both UNKNOWN (exit 2), never a quiet pass.

def _edited_sent_item_range(ob, repo: Path, ledger: Path) -> tuple[str, str]:
    """Send SENT_ITEM (a good row lands in `ledger`), then edit it; returns (base sha, the sent key)."""
    key = _record_sent(ob, repo, ledger)
    base = git(repo, "rev-parse", "HEAD")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nEdited after it was sent.\n")}, "edit\n\nDoctrine-Export: none\n")
    return base, key


def test_a_ledger_that_cannot_be_opened_fails_closed(ob, repo, tmp_path, capsys):
    ledger = tmp_path / "sent.jsonl"
    ledger.mkdir()   # exists, is not a file: reading it raises OSError (PermissionError / IsADirectoryError)
    commit(repo, {SENT_ITEM: item_text()}, "file it\n\nDoctrine-Export: outbox\n")
    base = git(repo, "rev-parse", "HEAD")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nEdited.\n")}, "edit\n\nDoctrine-Export: none\n")
    assert _check_commits(ob, repo, base, ledger) == 2
    cap = capsys.readouterr()
    assert "UNKNOWN" in cap.err and "sent-ledger-unreadable" in cap.err and str(ledger) in cap.err, cap.err
    assert "check-commits OK" not in cap.out and "SKIPPED" not in cap.out, cap.out


def test_a_ledger_whose_read_raises_oserror_fails_closed(ob, repo, tmp_path, capsys, monkeypatch):
    """A locked ledger: the file is there (is_file is true) but the read raises. No real lock, so nothing can hang."""
    ledger = tmp_path / "sent.jsonl"
    base, _key = _edited_sent_item_range(ob, repo, ledger)
    real_read_text = Path.read_text

    def locked(self, *args, **kwargs):
        if self == ledger:
            raise PermissionError(13, "The process cannot access the file because it is being used by another process")
        return real_read_text(self, *args, **kwargs)

    monkeypatch.setattr(Path, "read_text", locked)
    assert _check_commits(ob, repo, base, ledger) == 2
    cap = capsys.readouterr()
    assert "UNKNOWN" in cap.err and "sent-ledger-unreadable" in cap.err and "being used by another process" in cap.err, cap.err
    assert "check-commits OK" not in cap.out and "SKIPPED" not in cap.out, cap.out


def test_a_ledger_with_invalid_utf8_fails_closed(ob, repo, tmp_path, capsys):
    ledger = tmp_path / "sent.jsonl"
    base, _key = _edited_sent_item_range(ob, repo, ledger)
    with open(ledger, "ab") as fh:
        fh.write(b'{"key": "\xff\xfe\xfa", "item": "latin-1 junk"}\n')
    assert _check_commits(ob, repo, base, ledger) == 2
    cap = capsys.readouterr()
    assert "UNKNOWN" in cap.err and "sent-ledger-unreadable" in cap.err, cap.err
    assert "check-commits OK" not in cap.out and "SKIPPED" not in cap.out, cap.out


def test_pre_push_refuses_a_push_it_could_not_check_against_an_unreadable_default_ledger(ob, repo, monkeypatch, capsys):
    """The pre-push hook already turns an Unknown into a refused push (exit 1), the same shape an unresolvable range gets."""
    ledger = repo / ob.LEDGER_REL
    base, _key = _edited_sent_item_range(ob, repo, ledger)
    ledger.write_bytes(ledger.read_bytes() + b"\xff\xfe\n")
    head = git(repo, "rev-parse", "HEAD")
    assert run_pre_push(ob, repo, monkeypatch, push_line(head, base)) == 1
    err = capsys.readouterr().err
    assert "PUSH REFUSED" in err and "sent-ledger-unreadable" in err, err


@pytest.mark.parametrize("bad_line", [
    "{not json",                                         # unparseable
    json.dumps({"item": "no-key"}),                      # no key
    json.dumps({"key": "", "item": "empty-key"}),        # empty key
    json.dumps({"key": 42, "item": "int-key"}),          # non-string key
    json.dumps({"key": None, "item": "null-key"}),
    json.dumps({"key": "not-a-sixteen-hex-key"}),        # string, wrong shape (the writer emits 16 lowercase hex)
    json.dumps({"key": "0123456789ABCDEF"}),             # uppercase hex is not what the writer emits
    json.dumps({"key": "0123456789abcde"}),              # one short
    json.dumps(["key"]),                                 # a row that is not an object
])
def test_a_ledger_with_a_malformed_row_beside_a_good_one_fails_closed_and_counts_it(ob, repo, tmp_path, capsys, bad_line):
    """Not a quiet use of the good rows: the guard would run on a partial key set without saying so."""
    ledger = tmp_path / "sent.jsonl"
    base, _key = _edited_sent_item_range(ob, repo, ledger)
    with open(ledger, "a", encoding="utf-8", newline="\n") as fh:
        fh.write(bad_line + "\n")
    assert _check_commits(ob, repo, base, ledger) == 2
    cap = capsys.readouterr()
    assert "UNKNOWN" in cap.err and "sent-ledger-partial" in cap.err and "1 of 2" in cap.err, (bad_line, cap.err)
    assert "check-commits OK" not in cap.out and "SKIPPED" not in cap.out, (bad_line, cap.out)


def test_a_ledger_of_only_malformed_rows_fails_closed(ob, repo, tmp_path, capsys):
    commit(repo, {SENT_ITEM: item_text()}, "file it\n\nDoctrine-Export: outbox\n")
    base = git(repo, "rev-parse", "HEAD")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nEdited.\n")}, "edit\n\nDoctrine-Export: none\n")
    ledger = tmp_path / "sent.jsonl"
    ledger.write_text('{not json\n{"item": "no-key"}\n["key"]\n', encoding="utf-8")
    assert _check_commits(ob, repo, base, ledger) == 2
    cap = capsys.readouterr()
    assert "sent-ledger-partial" in cap.err and "3 of 3" in cap.err, cap.err


def test_a_clean_ledger_with_blank_lines_still_judges_and_still_catches_the_edit(ob, repo, tmp_path, capsys):
    """Blank lines are not rows: a clean ledger behaves as before, the edit is refused by name and key."""
    ledger = tmp_path / "sent.jsonl"
    base, key = _edited_sent_item_range(ob, repo, ledger)
    ledger.write_text("\n" + ledger.read_text(encoding="utf-8") + "\n   \n", encoding="utf-8")
    assert _check_commits(ob, repo, base, ledger) == 1
    cap = capsys.readouterr()
    assert f"SENT_ITEM_EDITED {SENT_ITEM} key={key}" in cap.err and "sent-ledger" not in cap.err, cap.err


def test_a_clean_ledger_and_an_absent_ledger_behave_as_before(ob, repo, tmp_path, capsys):
    """Pins both ends: a clean ledger lets an unsent-item edit pass with OK (no skip line); an absent ledger is the typed skip."""
    clean = tmp_path / "sent.jsonl"
    commit(repo, {SENT_ITEM: item_text()}, "file it\n\nDoctrine-Export: outbox\n")
    clean.write_text(json.dumps({"key": "0123456789abcdef"}) + "\n", encoding="utf-8")
    base = git(repo, "rev-parse", "HEAD")
    commit(repo, {SENT_ITEM: item_text(body="### A finding\nStill editable.\n")}, "edit\n\nDoctrine-Export: none\n")
    assert _check_commits(ob, repo, base, clean) == 0
    out = capsys.readouterr().out
    assert "check-commits OK" in out and "SKIPPED" not in out, out
    assert _check_commits(ob, repo, base, tmp_path / "no-such-ledger.jsonl") == 0
    out = capsys.readouterr().out
    assert "sent-ledger-absent" in out and "SKIPPED" in out and "check-commits OK" not in out, out


# ---- every ledger reader shares the strict read (OUTBOX-SENT-GUARD-LEDGER-READ-HARDENING-1 r2) ----
# r1 hardened only the guard's read. The drain's `read_ledger_keys` (drain, drain_kernel_filing, compute_debt) still let a
# PermissionError / UnicodeDecodeError escape untyped, dropped a corrupt row without a word, and took any string as a key.
# Discovery also read an inaccessible ledger as ABSENT, which skipped the guard.

GOOD_KEY = "0123456789abcdef"


def _ledger_with(tmp_path: Path, *lines: str) -> Path:
    ledger = tmp_path / "sent.jsonl"
    ledger.write_text("".join(line + "\n" for line in lines), encoding="utf-8")
    return ledger


def test_read_ledger_keys_returns_the_keys_of_a_clean_ledger_and_nothing_for_an_absent_one(ob, tmp_path):
    ledger = _ledger_with(tmp_path, json.dumps({"key": GOOD_KEY}), "", json.dumps({"key": "fedcba9876543210", "item": "x"}))
    assert ob.read_ledger_keys(ledger) == {GOOD_KEY, "fedcba9876543210"}
    assert ob.read_ledger_keys(tmp_path / "no-such-ledger.jsonl") == set()
    assert ob.read_ledger_keys(_ledger_with(tmp_path, "", "   ")) == set()   # blank lines are not rows


def test_read_ledger_keys_on_a_locked_ledger_is_a_typed_unknown(ob, tmp_path, monkeypatch):
    ledger = _ledger_with(tmp_path, json.dumps({"key": GOOD_KEY}))
    real_read_text = Path.read_text

    def locked(self, *args, **kwargs):
        if self == ledger:
            raise PermissionError(13, "The process cannot access the file because it is being used by another process")
        return real_read_text(self, *args, **kwargs)

    monkeypatch.setattr(Path, "read_text", locked)
    with pytest.raises(ob.Unknown) as excinfo:
        ob.read_ledger_keys(ledger)
    assert excinfo.value.code == "sent-ledger-unreadable" and "being used by another process" in excinfo.value.detail


def test_read_ledger_keys_on_a_non_utf8_ledger_is_a_typed_unknown(ob, tmp_path):
    ledger = _ledger_with(tmp_path, json.dumps({"key": GOOD_KEY}))
    with open(ledger, "ab") as fh:
        fh.write(b"\xff\n")
    with pytest.raises(ob.Unknown) as excinfo:
        ob.read_ledger_keys(ledger)
    assert excinfo.value.code == "sent-ledger-unreadable"


def test_read_ledger_keys_with_a_corrupt_row_beside_a_good_one_is_partial_and_counts_it(ob, tmp_path):
    ledger = _ledger_with(tmp_path, json.dumps({"key": GOOD_KEY}), "{bad")
    with pytest.raises(ob.Unknown) as excinfo:
        ob.read_ledger_keys(ledger)
    assert excinfo.value.code == "sent-ledger-partial" and "1 of 2" in excinfo.value.detail


@pytest.mark.parametrize("bad_line", [
    json.dumps({"key": ""}),                       # empty key
    json.dumps({"key": 42}),                       # non-string key
    json.dumps({"key": "not-a-sixteen-hex-key"}),  # string, wrong shape
    json.dumps({"item": "no-key"}),
    json.dumps(["key"]),
])
def test_read_ledger_keys_never_uses_a_malformed_key_as_a_key(ob, tmp_path, bad_line):
    ledger = _ledger_with(tmp_path, bad_line)
    with pytest.raises(ob.Unknown) as excinfo:
        ob.read_ledger_keys(ledger)
    assert excinfo.value.code == "sent-ledger-partial" and "1 of 1" in excinfo.value.detail


def test_debt_on_an_unreadable_ledger_is_unknown_not_nothing_owed(ob, repo, tmp_path, capsys):
    """compute_debt shares the read: a corrupt ledger is `debt: UNKNOWN` (exit 2), never a count taken on a partial key set."""
    commit(repo, {SENT_ITEM: item_text()}, "file it\n\nDoctrine-Export: outbox\n")
    ledger = _ledger_with(tmp_path, json.dumps({"key": GOOD_KEY}), "{bad")
    assert ob.cmd_debt(repo, "HEAD", ledger) == 2
    assert "UNKNOWN" in capsys.readouterr().out
    assert ob.cmd_debt(repo, "HEAD", tmp_path / "no-such-ledger.jsonl") == 1   # ABSENT is unchanged: everything is owed


class _StatDenied:
    """Path.stat that raises PermissionError for one path, as an ACL-protected ledger does."""

    def __init__(self, monkeypatch, target: Path):
        real = Path.stat

        def stat(path_self, *args, **kwargs):
            if path_self == target:
                raise PermissionError(13, "Access is denied")
            return real(path_self, *args, **kwargs)

        monkeypatch.setattr(Path, "stat", stat)


def test_a_ledger_whose_stat_is_denied_is_unreadable_not_absent_for_an_explicit_path(ob, repo, tmp_path, monkeypatch, capsys):
    ledger = tmp_path / "sent.jsonl"
    base, _key = _edited_sent_item_range(ob, repo, ledger)
    _StatDenied(monkeypatch, ledger)
    skips: list[str] = []
    with pytest.raises(ob.Unknown) as excinfo:
        ob.check_commits(repo, f"{base}..HEAD", [], ledger=ledger, skips=skips)
    assert excinfo.value.code == "sent-ledger-unreadable" and "Access is denied" in excinfo.value.detail
    assert skips == [], "an inaccessible ledger is UNKNOWN, never the `sent-ledger-absent` skip"
    assert _check_commits(ob, repo, base, ledger) == 2
    cap = capsys.readouterr()
    assert "UNKNOWN" in cap.err and "sent-ledger-unreadable" in cap.err and "sent-ledger-absent" not in cap.out, (cap.out, cap.err)


def test_a_ledger_whose_stat_is_denied_is_unreadable_not_absent_for_the_default_path(ob, repo, monkeypatch):
    own = repo / ob.LEDGER_REL
    base, _key = _edited_sent_item_range(ob, repo, own)
    _StatDenied(monkeypatch, own)
    skips: list[str] = []
    with pytest.raises(ob.Unknown) as excinfo:
        ob.check_commits(repo, f"{base}..HEAD", [], skips=skips)
    assert excinfo.value.code == "sent-ledger-unreadable" and skips == []


# ---------- no tracked card re-appends a card id the bus already holds (DOCTRINE-OUTBOX-DUPLICATE-CARD-IDS-1) ----------

# A drain appends a card whose idempotency key is not on the bus tip. When the card's `## ` id IS already there (the item was
# published, then edited, so its key changed), the tip's validate-cards.mjs refuses the would-be file as a duplicate card id:
# CARD_INVALID on every drain, so the drain exits 1 forever and a real refusal hides behind it (ledger 2026-11-22T08:46:39Z).
# The bus's card ids and their outbox keys travel with the tests as DATA, pinned by bus sha and sha256, so hosted CI runs this
# with no bus clone; FACTORY_BUS_CLONE, when set, is checked AGAINST the fixture and its tip's cards are added to it.
BUS_CARD_IDS_FIXTURE = RUNNER_FIXTURE_DIR / "bus-card-ids.mlv-app.fdbdef36.json"
_BUS_KEY_RE = re.compile(r"outbox:([0-9a-f]{16})")   # the drain's key_on_bus is a substring test for `outbox:<key>` anywhere (A5)
_HEX40_RE = re.compile(r"[0-9a-f]{40}")   # always .fullmatch: `$` admits a trailing LF (adversary df8c3bdc A14)


def card_ids(text: str, ws: str) -> list[str]:
    """Every card id in `text` as the bus validator reads one: each LF row that opens `## `, its text[3:] trimmed with the JS
    whitespace set `ws` (the tool's _JS_WS_CHARS). Every row, not only the first: one item body can render two cards (A1, A3)."""
    return [row[3:].strip(ws) for row in text.replace("\r\n", "\n").split("\n") if row.startswith("## ")]


def _bus_card_rows(cards_md: str, ws: str) -> list[tuple[str | None, str]]:
    """(the id of the card the row is in, or None outside every card, the row) for each LF row, with the card extents of the bus
    validator (validate-cards.mjs parseCardsFile): a card runs from its `## ` row, which is in it, up to the next `## ` row or
    the next row that opens `no-card:`, which closes it and is in no card (adversary df8c3bdc A8)."""
    rows: list[tuple[str | None, str]] = []
    current = None
    for row in cards_md.replace("\r\n", "\n").split("\n"):
        if row.startswith("## "):
            current = row[3:].strip(ws)
        elif row.startswith("no-card:"):
            current = None
        rows.append((current, row))
    return rows


def bus_card_keys(cards_md: str, ws: str) -> tuple[dict[str, list[str]], set[str]]:
    """({card id: [every outbox key in its rows]}, every outbox key anywhere in the file), each card's rows as _bus_card_rows reads
    them, its id read as card_ids reads one."""
    cards: dict[str, list[str]] = {}
    for current, row in _bus_card_rows(cards_md, ws):
        if current is not None:
            cards.setdefault(current, [])
            for key in _BUS_KEY_RE.findall(row):   # one at a time: a row may hold a key twice (adversary 68123c08 A7)
                if key not in cards[current]:
                    cards[current].append(key)
    return cards, set(_BUS_KEY_RE.findall(cards_md))


def bus_keys_outside_cards(cards_md: str) -> set[str]:
    """Every outbox key in a row outside every card (_bus_card_rows): before the first card, and in a `no-card:` row and the rows
    after it up to the next card (adversary df8c3bdc A8). Which card a row is in never depends on its id's whitespace."""
    return {k for current, row in _bus_card_rows(cards_md, "") if current is None for k in _BUS_KEY_RE.findall(row)}


# The closed set of retirements (Sol r1 B1): item path -> (the bus commit that first added its cards, every card id its body
# carries, in order). `published_as` on any other item, or a different claim or id list on these, is refused by the guard and the
# backfill companion alike, so a claim can never quietly retire a new item. A new retirement is a reviewed edit of THIS map.
RETIRED_CARDS: dict[str, tuple[str, tuple[str, ...]]] = {
    "doctrine-outbox/20261017-doctrine-outbox-route-exercise-candidate.md":
        ("b9a45a7421924ae1557e03067abc82c8de217f91", ("mlv-app/one-config-driven-doctrine-outbox-exercise-3",)),
    "doctrine-outbox/20261019-doctrine-outbox-ruling-supersedes-candidate.md":
        ("918e8e40316c84b47b77464e322927f824c12d7e", ("mlv-app/one-config-driven-doctrine-outbox-ruling-supersedes-1",)),
    "doctrine-outbox/20261020-doctrine-outbox-markup-forms-candidate.md":
        ("5b3ed14b20b67aa4c2b43684ceed3981962c4db4", ("mlv-app/one-config-driven-doctrine-outbox-markup-forms-1",)),
}
# The fixture is anchored in test source (Sol r1 B3): sha256 of its bytes with CRLF read as LF. A well-formed but false first_in,
# key or digest edited into the fixture fails offline until this pin moves with it, in the same reviewed diff.
# A refresh past a bus snapshot that REMOVED a card drops it from `cards` and records {id: its first_in} under `removed_cards`
# (optional, absent while nothing is removed): a `published_as` claim is about that history (sol r10 B3).
BUS_CARD_IDS_FIXTURE_SHA256 = "1c71cbae797b40353009058e8aa976fc871b8a6652b40e1a5d2b6c688eb2beeb"
# Offline, a card item whose ids the fixture lacks is only known unpublished as of bus_committed_at. Its key must not have changed
# after that time, less this margin for clock skew between the bus and this repo (Sol r1 B2).
BUS_SNAPSHOT_SKEW_SEC = 86400


def load_bus_card_ids_fixture(raw: bytes | None = None) -> dict:
    """The fixture manifest, refused unless its bytes are the ones BUS_CARD_IDS_FIXTURE_SHA256 pins (B3)."""
    raw = BUS_CARD_IDS_FIXTURE.read_bytes() if raw is None else raw
    digest = hashlib.sha256(raw.replace(b"\r\n", b"\n")).hexdigest()
    assert digest == BUS_CARD_IDS_FIXTURE_SHA256, (
        f"{BUS_CARD_IDS_FIXTURE.name} sha256 {digest} is not the pinned BUS_CARD_IDS_FIXTURE_SHA256; a fixture refresh moves the pin")
    return json.loads(raw.decode("utf-8"))


# What every git read the guard makes (bus clone and project alike) runs with, after every inherited GIT_* variable is dropped:
# GIT_NO_LAZY_FETCH=1, so a partial clone missing an object fails the read instead of fetching and storing it (A7);
# GIT_NO_REPLACE_OBJECTS=1, so a refs/replace/<sha> cannot swap the tree or blob a named commit reads as (adversary df8c3bdc A10);
# GIT_TRACE2*=0, which outranks a trace2 target set in the user's or system git config, so no read writes a trace file (A11).
GUARD_GIT_ENV = {"GIT_NO_LAZY_FETCH": "1", "GIT_NO_REPLACE_OBJECTS": "1", "GIT_TRACE2": "0", "GIT_TRACE2_EVENT": "0",
                 "GIT_TRACE2_PERF": "0"}
# the bound the tool's own git calls run under (_run_git): a clone on a stalled volume raises, it never hangs the guard
BUS_GIT_TIMEOUT_SEC = 120


def _bus_git_env() -> dict[str, str]:
    """The environment for a git read of the bus clone: every inherited GIT_* variable dropped, so an inherited GIT_DIR,
    GIT_INDEX_FILE or GIT_TRACE* can neither redirect the read nor make it write a trace file (Sol r1 T-01), then GUARD_GIT_ENV."""
    return {**{k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}, **GUARD_GIT_ENV}


@contextlib.contextmanager
def _guard_git_environ():
    """os.environ as _bus_git_env builds it, for the tool's own git calls (they read os.environ), restored on the way out."""
    saved = dict(os.environ)
    try:
        for name in [k for k in os.environ if k.upper().startswith("GIT_")]:
            del os.environ[name]
        os.environ.update(GUARD_GIT_ENV)
        yield
    finally:
        os.environ.clear()
        os.environ.update(saved)


def _git_bool_true_or_unknown(value: str | None) -> bool:
    """True unless git reads the config `value` as false (None: a key with no `=`, which git reads as true). False is only what
    git_config_bool reads as false: false, no, off, the empty string, or an integer that is zero (C whitespace, as strtoimax skips
    it, then an optional sign, 0x hex or decimal digits, an optional k/m/g unit: adversary 0ef79dc9 A7). Anything git refuses
    to read reads as true here: unknown is never "not a promisor" (A5)."""
    if value is None or not value.isascii():
        return True   # git compares ASCII only: a non-ASCII value (`0` + U+212A KELVIN SIGN) is one it refuses (dace482c A7)
    v = value.lower()
    if v in ("false", "no", "off", ""):
        return False
    number = re.fullmatch(r"[ \t\n\v\f\r]*[-+]?(?:0x([0-9a-f]+)|([0-9]+))[kmg]?", v)
    return number is None or set(number.group(1) or number.group(2)) != {"0"}


def _config_records(listing_z: str) -> list[tuple[str, str, str]]:
    """(key as git prints it, "\\n" or "" for a key with no value, value) for each record of `git config --list -z`: records end in NUL
    and a key ends at the first LF, so a value holding a line feed stays one record (adversary 0ef79dc9 A6)."""
    # git prints the section and the name lower-cased and keeps a subsection's case (`remote.Origin.fetch` is not origin's:
    # adversary dace482c A5), so the key is taken as printed
    return [(k, s, v) for k, s, v in (record.partition("\n") for record in listing_z.split("\0") if record)]


def _ref_stored(clone: str, run_git, ref: str) -> bool:
    """Whether the files backend stores `ref` at all, readable or not: a loose file, or a packed-refs row naming it. for-each-ref
    drops a broken ref (`not-a-sha`) silently, so its absence there is not absence (adversary dace482c A6)."""
    for path in (ref, "packed-refs"):
        where = (run_git(clone, "rev-parse", "--git-path", path) or "").strip()
        if not where:
            continue
        stored = Path(where) if Path(where).is_absolute() else Path(clone) / where
        if path == ref and stored.is_file():
            return True
        if path == "packed-refs" and stored.is_file() and any(
                row.rstrip("\r").endswith(f" {ref}") for row in stored.read_text(encoding="utf-8", errors="replace").split("\n")):
            return True
    return False


def _config_key(key: str) -> tuple[str, str | None, str]:
    """(section, subsection or None, name) of a key as `git config --list` prints it, split as git splits one: the section runs
    to the first dot and the name from the last, so `remote.origin.archive.url` is the remote `origin.archive`'s url (adversary
    258f9418 A4) and `remote.promisor` has no subsection at all (b8f7e762 A5). git prints the section and the name lower-cased and
    keeps the subsection's case (`remote.Origin.url` is not origin's: dace482c A5)."""
    first, last = key.find("."), key.rfind(".")
    return key[:first], (key[first + 1:last] if last > first else None), key[last + 1:]


def _partial_clone_rows(records: list[tuple[str, str, str]]) -> list[str]:
    """The records that make a clone partial: the extensions.partialclone key, any remote.<name>.partialclonefilter key, and a
    remote.<name>.promisor that git reads as true (_git_bool_true_or_unknown; a key with no value is true: df8c3bdc A5). Keys are
    read whole (_config_key): extensions.partialclonearchive, remote.promisor and remote.partialclonefilter are other keys
    (adversary b8f7e762 A5)."""
    rows = []
    for k, s, v in records:
        section, sub, name = _config_key(k)
        if (section, sub, name) == ("extensions", None, "partialclone") or (section == "remote" and sub is not None and (
                name == "partialclonefilter" or (name == "promisor" and _git_bool_true_or_unknown(v if s else None)))):
            rows.append(f"{k}={v}")
    return rows


def _config_names_origin(records: list[tuple[str, str, str]]) -> bool:
    """Whether a config record configures the remote named exactly `origin` (_config_key)."""
    return any(_config_key(k)[:2] == ("remote", "origin") for k, _s, _v in records)


def _bus_git(clone: str, *args: str) -> str | None:
    """stdout of one read-only git command in the bus clone (LF), or None when git fails: unread is never empty. A byte that is not
    UTF-8 reads as U+FFFD, as the bus validator (Node) and the drain's text reader read it (adversary dace482c A9). A read past
    BUS_GIT_TIMEOUT_SEC raises TimeoutExpired: it is no answer, and None would read as absence to a caller that probes."""
    proc = subprocess.run(["git", "-C", clone, *args], capture_output=True, env=_bus_git_env(), timeout=BUS_GIT_TIMEOUT_SEC)
    if proc.returncode != 0:
        return None
    raw = proc.stdout.replace(b"\r\n", b"\n")
    return _GitText(raw.decode("utf-8", errors="replace"), raw, proc.stdout)


class _GitText(str):
    """git's stdout as text (U+FFFD for a byte that is not UTF-8), carrying the LF bytes it was read from in `.raw`, so a digest
    of the file's bytes is taken over those bytes and not over the replacement text (adversary b8f7e762 A6), and in `.written` the
    bytes exactly as git wrote them, line endings included (sol r10 B2)."""

    def __new__(cls, text: str, raw: bytes, written: bytes | None = None):
        self = super().__new__(cls, text)
        self.raw = raw
        self.written = raw if written is None else written
        return self


def _bus_tip_cards_text(clone: str, tip: str, path: str, run_git=_bus_git) -> str | None:
    """The cards file at the tip with the line endings its blob holds, which the drain's append_block_to_file reads to choose its
    own (a CRLF file ending in a lone CR is refused, its LF reading is not: sol r10 B2). None when it does not read."""
    shown = run_git(clone, "show", f"{tip}:{path}")
    return shown.written.decode("utf-8", errors="replace") if isinstance(shown, _GitText) else shown


def _lf_bytes(text: str) -> bytes:
    """The LF bytes a read came from: a _GitText's own bytes, else (a seam's plain text) its UTF-8 encoding."""
    return text.raw if isinstance(text, _GitText) else text.encode("utf-8")


def bus_first_added(log_text: str, ws: str) -> dict[str, str]:
    """{card id: the commit whose diff first added a `## ` row reading as that id} from `git log --reverse --format=commit %H -p
    --unified=0` over the cards file: the oldest `+## ` row wins, read as card_ids reads a heading."""
    first: dict[str, str] = {}
    current = ""
    for row in log_text.split("\n"):
        if row.startswith("commit ") and _HEX40_RE.fullmatch(row[7:].strip()):
            current = row[7:].strip()
        elif row.startswith("+## ") and current:
            first.setdefault(row[4:].strip(ws), current)
    return first


class _BusCards(dict):
    """The cards the bus holds now ({card id: {"keys", "first_in"}}), and in `.first_added` the commit that first added each card its
    history ever held, one the tip has since removed included: a `published_as` claim is about that history, never about the
    tip (adversary 52f1ffb5 A6)."""

    def __init__(self, cards: dict[str, dict], first_added: dict[str, str]):
        super().__init__(cards)
        self.first_added = first_added


def _bus_spec_files(clone: str, tip: str, run_git=_bus_git) -> list[str]:
    """The files directly under specs/ at the bus tip: what the tip's validator lists for its roster (busMembers) in the drain's
    checkout of that tip (adversary 52f1ffb5 A3). Whether a link there is a file is the checkout's to say, so one is refused."""
    listing = run_git(clone, "ls-tree", "-z", tip, "--", "specs/")
    assert listing, f"FACTORY_BUS_CLONE={clone!r}: specs/ at the tip {tip[:12]} does not read; unread is not an empty roster"
    entries = [(head.split(" ")[0], path) for head, _tab, path in (record.partition("\t") for record in listing.split("\0") if record)]
    links = [path for mode, path in entries if mode == "120000"]
    assert not links, f"FACTORY_BUS_CLONE={clone!r}: {links} at the tip {tip[:12]} are links, so the bus roster is unknown"
    return [path for mode, path in entries if mode in ("100644", "100755")]


def _bus_cards_on_record(mod, meta: dict | None = None, clone: str | None = None,
                         run_git=_bus_git) -> tuple[dict[str, dict], set[str], str, int | None]:
    """({card id: {"keys", "first_in"}}, every key on the bus, the bus tip read or "", the snapshot time or None) from the fixture.
    The manifest is checked whole (A6) and, read from disk, against its pinned digest (B3). With a bus clone (FACTORY_BUS_CLONE) its
    file at bus_sha must equal the fixture, bus_committed_at must be bus_sha's commit time, its tip must be readable (A4), every
    first_in is re-derived from the clone's own history of the file and must agree (B3), and the tip's cards are added with their
    derived first_in (B4). The snapshot time is None once a tip was read: the tip, not the snapshot, then says what is on the bus."""
    meta = meta if meta is not None else load_bus_card_ids_fixture()
    # a mapping before any field is read (adversary 8214b669 A6)
    assert isinstance(meta, dict), f"fixture manifest is a {type(meta).__name__}, not a mapping"
    # every width check is a fullmatch: `$` admits a trailing LF (adversary df8c3bdc A14)
    assert isinstance(meta.get("bus_sha"), str) and _HEX40_RE.fullmatch(meta["bus_sha"]) and meta["bus_sha"][:8] in BUS_CARD_IDS_FIXTURE.name, "fixture bus_sha"
    # the fixture answers for the one path it names. An alias of it (specs/mlv-app/CARDS.md, 8214b669 A4) is the same file on a
    # case-insensitive bus checkout and another file on a case-sensitive one, and in git's tree always, so it is refused by
    # name: read as the fixture's file it would pass a card the drain refuses (adversary 68123c08 A3)
    assert isinstance(meta.get("path"), str) and (meta["path"] == mod.CARDS_TARGET or not _folds_to_same_bus_file(meta["path"], mod.CARDS_TARGET)), (
        f"cards_target {mod.CARDS_TARGET!r} differs from the fixture's only as an alias (fixture path {meta.get('path')!r}): whether both "
        f"name one file is the bus volume's to say; spell cards_target as the fixture does, or refresh {BUS_CARD_IDS_FIXTURE.name}")
    assert meta["path"] == mod.CARDS_TARGET, f"fixture path {meta['path']!r} is not {mod.CARDS_TARGET}"
    assert isinstance(meta.get("sha256_lf"), str) and re.fullmatch(r"[0-9a-f]{64}", meta["sha256_lf"]), "fixture sha256_lf"
    assert type(meta.get("bus_committed_at")) is int and 0 < meta["bus_committed_at"] < 2 ** 32, "fixture bus_committed_at"
    key_ok = re.compile(r"[0-9a-f]{16}").fullmatch
    assert isinstance(meta.get("keys_outside_cards"), list) and all(
        isinstance(k, str) and key_ok(k) for k in meta["keys_outside_cards"]), "fixture keys_outside_cards"
    # a mapping of card records, each one a mapping, before any field is read (adversary b8f7e762 A10)
    assert isinstance(meta.get("cards"), dict) and meta["cards"] and all(
        isinstance(v, dict) and isinstance(v.get("first_in"), str) and _HEX40_RE.fullmatch(v["first_in"]) and isinstance(v.get("keys"), list)
                                     and all(isinstance(k, str) and key_ok(k) for k in v["keys"])
                                     for v in meta["cards"].values()) and all(
        isinstance(card_id, str) and mod.CARD_HEADING_RE.fullmatch(f"## {card_id}") for card_id in meta["cards"]), "fixture cards"
    removed = meta.get("removed_cards", {})   # {id: first_in} of cards the bus history added and the snapshot no longer holds
    assert isinstance(removed, dict) and all(
        isinstance(card_id, str) and mod.CARD_HEADING_RE.fullmatch(f"## {card_id}") and card_id not in meta["cards"]
        and isinstance(first_in, str) and _HEX40_RE.fullmatch(first_in) for card_id, first_in in removed.items()), "fixture removed_cards"
    # (each card id canonical, as the bus validator's ID_RE reads one: adversary 0ef79dc9 A9)
    cards = {k: {"keys": list(v["keys"]), "first_in": v["first_in"]} for k, v in meta["cards"].items()}
    # every key in the file, as the drain's key_on_bus reads one: in a card's rows or outside every card (A11)
    all_keys = {k for v in cards.values() for k in v["keys"]} | set(meta["keys_outside_cards"])
    clone = os.environ.get("FACTORY_BUS_CLONE", "") if clone is None else clone
    if not clone:
        history = {**removed, **{card_id: v["first_in"] for card_id, v in cards.items()}}
        return _BusCards(cards, history), all_keys, "", meta["bus_committed_at"]
    # a partial (promisor) clone could fetch and store a missing object on any read below, and GIT_NO_LAZY_FETCH is unknown to a
    # git older than 2.44, so such a clone is refused before the first object read, whatever git runs (adversary 82669b17 A6)
    cfg = run_git(clone, "config", "--list", "-z")
    assert cfg is not None, f"FACTORY_BUS_CLONE={clone!r}: its git config does not read; unread is not a full clone"
    config_rows = _config_records(cfg)
    promisor = _partial_clone_rows(config_rows)
    assert not promisor, f"FACTORY_BUS_CLONE={clone!r} is a partial clone ({promisor}); use a full clone of the bus"
    pinned = run_git(clone, "show", f"{meta['bus_sha']}:{meta['path']}")
    assert pinned is not None, f"FACTORY_BUS_CLONE={clone!r} holds no {meta['path']} at {meta['bus_sha']}"
    # over the file's own LF bytes, never over the U+FFFD text a byte that is not UTF-8 reads as (adversary b8f7e762 A6)
    assert hashlib.sha256(_lf_bytes(pinned)).hexdigest() == meta["sha256_lf"], "the fixture's sha256_lf is not the bus file's"
    pinned_cards, pinned_keys = bus_card_keys(pinned, mod._JS_WS_CHARS)
    assert pinned_cards == {k: v["keys"] for k, v in cards.items()}, f"{BUS_CARD_IDS_FIXTURE.name} does not match the bus at {meta['bus_sha']}"
    assert pinned_keys == all_keys, f"{BUS_CARD_IDS_FIXTURE.name} keys_outside_cards does not match the bus at {meta['bus_sha']}"
    # and each key where the fixture says it is: the keys outside every card are exactly keys_outside_cards (A9, df8c3bdc A8)
    assert bus_keys_outside_cards(pinned) == set(meta["keys_outside_cards"]), (
        f"{BUS_CARD_IDS_FIXTURE.name} keys_outside_cards does not match the bus at {meta['bus_sha']} (keys outside every card)")
    ct = (run_git(clone, "show", "-s", "--format=%ct", meta["bus_sha"]) or "").strip()
    assert ct == str(meta["bus_committed_at"]), f"fixture bus_committed_at {meta['bus_committed_at']} is not {meta['bus_sha'][:8]}'s commit time {ct!r}"
    # origin/master when the clone has an origin remote, lists that ref, or holds it as a symbolic ref, else master: a present
    # ref that does not resolve fails, and never falls through to an older local master (adversary 82669b17 A7). for-each-ref
    # silently drops a dangling or broken ref, so its absence from that list alone is not absence (adversary df8c3bdc A6).
    refs = run_git(clone, "for-each-ref", "--format=%(refname)", "refs/remotes/origin/master", "refs/heads/master")
    assert refs is not None, f"FACTORY_BUS_CLONE={clone!r}: its refs do not read; unread is not empty"
    present = refs.split()
    # any remote.origin.<name> key is an origin remote, a fetch-only one included (adversary 0ef79dc9 A8); remote.origin.archive.url
    # is the remote origin.archive's (258f9418 A4)
    has_origin = (_config_names_origin(config_rows) or "refs/remotes/origin/master" in present
                  or run_git(clone, "symbolic-ref", "--quiet", "refs/remotes/origin/master") is not None
                  or _ref_stored(clone, run_git, "refs/remotes/origin/master"))
    ref = "refs/remotes/origin/master" if has_origin else next((r for r in ("refs/heads/master",) if r in present), "")
    assert ref, f"FACTORY_BUS_CLONE={clone!r}: neither origin/master nor master resolves; unread is not empty"
    # one exact read of the ref: a revision lookup of `refs/remotes/origin/master` tries refs/tags/refs/remotes/origin/master
    # when the exact ref is absent (adversary b8f7e762 A4), and show-ref --verify takes the full name only, following a symbolic
    # ref to its target (6a3d07fb A4). The commit is then read from that object id, so the ref is never resolved twice (6a3d07fb A6).
    oid = (run_git(clone, "show-ref", "--verify", "--hash", ref) or "").strip()
    assert _HEX40_RE.fullmatch(oid), (f"FACTORY_BUS_CLONE={clone!r}: {ref} is present but does not resolve to a commit; show-ref "
                                      f"--verify reads {oid or 'nothing'!r}; unread is not empty")
    tip = (run_git(clone, "rev-parse", "--verify", "--quiet", f"{oid}^{{commit}}") or "").strip()
    assert _HEX40_RE.fullmatch(tip), f"FACTORY_BUS_CLONE={clone!r}: {ref} is present but does not resolve to a commit; unread is not empty"
    # the tip replaces the snapshot only when it is at least as new (A6)
    assert run_git(clone, "merge-base", "--is-ancestor", meta["bus_sha"], tip) is not None, (
        f"FACTORY_BUS_CLONE={clone!r}: its tip {tip[:12]} does not contain the fixture's {meta['bus_sha'][:12]}; fetch the clone")
    # the drain's r14_gate refuses every card at a tip without the card validator (card_validator_on_bus: this same read), so no
    # card can be judged there: the vendored validator never stands in for one the bus lacks (adversary 68123c08 A4)
    assert run_git(clone, "cat-file", "-e", f"{tip}:{mod.CARD_VALIDATOR_REL}") is not None, (
        f"FACTORY_BUS_CLONE={clone!r}: the tip {tip[:12]} holds no {mod.CARD_VALIDATOR_REL}; the drain refuses every card there "
        f"(CARD_VALIDATOR_ABSENT), so no card can be judged")
    # every verdict on a block is the vendored validator's, and the drain runs the tip's own: they are one answer only while the
    # two files are the same, and a tip whose rules moved could hide a duplicate behind the old ones (adversary 52f1ffb5 A1). The
    # same holds for the one file the validator imports, which decides the roster (52f1ffb5 A3)
    for rel, vendored in ((mod.CARD_VALIDATOR_REL, VALIDATE_CARDS_MJS), (FLEET_MEMBERSHIP_REL, FLEET_MEMBERSHIP_MJS)):
        at_tip = run_git(clone, "show", f"{tip}:{rel}")
        assert at_tip is not None and _lf_bytes(at_tip) == vendored.read_bytes().replace(b"\r\n", b"\n"), (
            f"FACTORY_BUS_CLONE={clone!r}: {rel} at the tip {tip[:12]} is not the vendored {vendored.name}; "
            f"refresh {vendored.parent.name}/ from the bus, so blocks are judged as the drain judges them")
    # the drain appends only to a regular file (mode 100644 blob), so the tip's entry must be one: an executable blob, a symlink or
    # a directory is refused, never read as text (adversary dace482c A8)
    entry = run_git(clone, "ls-tree", tip, "--", meta["path"])
    assert entry is not None and entry.startswith("100644 blob ") and entry.count("\n") <= 1, (
        f"FACTORY_BUS_CLONE={clone!r}: {meta['path']} at {tip[:12]} is not a regular file ({(entry or 'unread').strip()!r})")
    newer = run_git(clone, "show", f"{tip}:{meta['path']}")
    assert newer is not None, f"FACTORY_BUS_CLONE={clone!r}: the tip {tip[:12]} does not read {meta['path']}; unread is not empty"
    # a heading first written in a merge resolution is in the merge's diff against its first parent (A8); topo order, so a parent
    # is always read before its child; --text, so a `-diff` or `binary` attribute cannot turn the patch into "Binary files
    # differ" and hide every added heading (adversary df8c3bdc A12)
    history = run_git(clone, "log", "--reverse", "--topo-order", "--diff-merges=first-parent", "--format=commit %H", "-p", "--text",
                      "--unified=0", "--no-color", "--no-ext-diff", "--no-textconv", tip, "--", meta["path"])
    assert history is not None, f"FACTORY_BUS_CLONE={clone!r}: the history of {meta['path']} at {tip[:12]} does not read"
    derived = bus_first_added(history, mod._JS_WS_CHARS)
    wrong = {k: (v["first_in"], derived.get(k)) for k, v in cards.items() if derived.get(k) != v["first_in"]}
    assert not wrong, f"fixture first_in is not the commit that first added the card on the clone (fixture, clone): {wrong}"
    wrong = {k: (v, derived.get(k)) for k, v in removed.items() if derived.get(k) != v}
    assert not wrong, f"fixture removed_cards is not the commit that first added the card on the clone (fixture, clone): {wrong}"
    # the tip alone says what is on the bus now: a card or key the tip removed is not on it (A3)
    newer_cards, newer_keys = bus_card_keys(newer, mod._JS_WS_CHARS)
    tip_cards = {card_id: {"keys": keys, "first_in": cards[card_id]["first_in"] if card_id in cards else derived.get(card_id)}
                 for card_id, keys in newer_cards.items()}
    return _BusCards(tip_cards, derived), newer_keys, tip, None


class _ConfigBytes:
    """Committed config bytes as the tool's load_config reads a path: read_text with the encoding it asks for (utf-8-sig)."""

    def __init__(self, raw: bytes, name: str):
        self.raw, self.name = raw, name

    def read_text(self, encoding: str = "utf-8") -> str:
        return self.raw.decode(encoding)

    def __str__(self) -> str:
        return self.name


def _configured_module(mod, raw: bytes, name: str):
    """A fresh tool module configured from the config bytes `raw`, parsed by the tool's own load_config (schema, unknown keys,
    utf-8-sig: adversary 0ef79dc9 A5), so a config the tool refuses raises mod.Refusal here too. Missing bytes are refused."""
    cfg = mod.load_config(_ConfigBytes(raw, name))
    spec = importlib.util.spec_from_file_location(f"doctrine_outbox_committed_{time.monotonic_ns()}", TOOL_SRC)
    committed = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(committed)
    committed.configure(cfg, mod.CONFIG_PATH)
    return committed


def _configured_state(module) -> dict[str, object]:
    """Every UPPER_CASE module global but where the config file sits (CONFIG_PATH, CONFIG_ROOT, CONFIG_ERROR), compiled patterns
    as (pattern, flags): everything configure installs, Law-4 screen included, compared whole (adversary 0ef79dc9 A5)."""
    def plain(value):
        if isinstance(value, re.Pattern):
            return ("re", value.pattern, value.flags)
        if isinstance(value, (tuple, list)):
            return [plain(v) for v in value]
        if isinstance(value, dict):
            return {k: plain(v) for k, v in value.items()}
        return value
    return {name: plain(value) for name, value in vars(module).items()
            if re.fullmatch(r"[A-Z][A-Z0-9_]*", name) and name not in ("CONFIG_PATH", "CONFIG_ROOT", "CONFIG_ERROR")}


def _same_bus_file(path: str, other: str) -> bool:
    """Whether the drain writing `path` in a bus checkout could write the file `other` names. The checkout may sit on a
    case-insensitive volume (NTFS, APFS), so names are compared as such a volume compares them: `\\` read as `/`, empty and `.`
    parts dropped, trailing dots and spaces dropped from each part (Win32 does), NFC, case folded (adversary 258f9418 A2). A
    part shaped as an 8.3 short name (`CARDS~1.MD`: at most 8 characters with a `~` and digits, then at most 3) may name any
    long file, and a `:` (an NTFS stream, `cards.md::$DATA`) any stream of one, so such a name is the same file (fail closed);
    a long name merely holding a `~` (`legacy~archive-cards.md`) is its own file (adversary 6a3d07fb A5). It errs only toward
    `same`: test_r6_a2_every_spelling_the_filesystem_opens_as_the_cards_file_is_the_cards_file checks it against the filesystem
    the test runs on."""
    return path == other or _bus_alias_unknown(path, other) or _bus_alias(path) == _bus_alias(other)


def _folds_to_same_bus_file(path: str, other: str) -> bool:
    """_same_bus_file without its fail-closed branch: the two names are one file on a volume that folds case, separators,
    trailing dots and spaces and NFC (an 8.3 short name or a `:` stream is never decided). On a case-sensitive volume they may
    be two files, so this only names an alias, and never accepts one (adversary 68123c08 A3)."""
    return path == other or (not _bus_alias_unknown(path, other) and _bus_alias(path) == _bus_alias(other))


def _bus_name_parts(name: str) -> list[str]:
    return [p for p in (p.rstrip(". ") for p in name.replace("\\", "/").split("/")) if p]


def _bus_alias(name: str) -> str:
    import unicodedata
    return "/".join(unicodedata.normalize("NFC", p).casefold() for p in _bus_name_parts(name))


def _bus_alias_unknown(path: str, other: str) -> bool:
    def short_name(part: str) -> bool:
        return re.fullmatch(r"[^.~\s]{0,7}~[0-9]{1,7}(?:\.[^.\s]{0,3})?", part) is not None and len(part.split(".")[0]) <= 8

    return ":" in path + other or any(short_name(p) for p in _bus_name_parts(path) + _bus_name_parts(other))


def _bus_validator_verdicts(blocks: list[tuple[str, str]], stripped: frozenset[str]) -> list[tuple[bool, bool]]:
    """For each (project, cards block the drain rendered), (refused on its own rows, two of its own cards share an id): what the
    bus validator says about the block's OWN rows whatever the file it is appended to holds. The drain appends a block last,
    after a blank row, starting at its `## ` row, so every row of the block is read inside the block (a card it opens, a
    `no-card:` row, a row after one) and every error the validator puts on one of those rows is the block's own (adversary
    258f9418 A3, b8f7e762 A3: an error with no card, a malformed `no-card:` say, included). The exceptions are context: a
    duplicate of a card id the file holds (only a duplicate inside the block counts, as the second flag) and an `applies` entry
    the bus roster lacks (the roster is the bus's, unknown here). The validator is the vendored validate-cards.mjs
    (parseCardsFile), run as the drain runs one: NODE_OPTIONS and NODE_PATH stripped (`stripped`, the tool's
    CARD_VALIDATOR_STRIPPED_ENV) and a fresh empty working directory (adversary b8f7e762 A8). With no node every answer is
    (False, False): nothing is refused (fail closed). Pinned against the whole file by
    test_r6_a3_the_validator_verdict_on_a_block_holds_whatever_the_file_before_it_holds."""
    import tempfile
    node = shutil.which("node")
    if not blocks or node is None:
        return [(False, False)] * len(blocks)
    script = (f"import {{ readFileSync }} from 'node:fs'; import {{ parseCardsFile }} from '{VALIDATE_CARDS_MJS.as_uri()}';\n"
              "const cases = JSON.parse(readFileSync(0, 'utf8'));\n"
              "process.stdout.write(JSON.stringify(cases.map(([project, block]) => {\n"
              "  const errors = parseCardsFile(block, project, [project]).errors;\n"
              "  const dup = (e) => e.reason.startsWith('duplicate card id');\n"
              "  return [errors.some((e) => e.line >= 1 && !dup(e) && !e.reason.startsWith('applies names ')), errors.some(dup)];\n"
              "})));\n")
    env = {k: v for k, v in os.environ.items() if k.upper() not in stripped}
    with tempfile.TemporaryDirectory(prefix="outbox-guard-node-cwd-") as child_cwd:
        result = subprocess.run([node, "--input-type=module", "-e", script], input=json.dumps(blocks), capture_output=True, text=True,
                                encoding="utf-8", timeout=180, env=env, cwd=child_cwd)
    # a validator that did not answer is no verdict: the guard fails rather than read it as "accepted" or "refused"
    assert result.returncode == 0, f"the vendored bus validator did not run: {result.stderr[:400]}"
    verdicts = json.loads(result.stdout)
    assert isinstance(verdicts, list) and len(verdicts) == len(blocks) and all(
        isinstance(v, list) and len(v) == 2 and all(type(b) is bool for b in v) for v in verdicts), result.stdout[:400]
    return [(own, dup) for own, dup in verdicts]


def _bus_validator_refuses(blocks: list[tuple[str, str]], stripped: frozenset[str]) -> list[bool]:
    """For each (project, rendered cards block), whether the bus validator refuses the block on its own rows, a duplicate id
    inside it included, so the drain can never publish it (_bus_validator_verdicts)."""
    return [own or dup for own, dup in _bus_validator_verdicts(blocks, stripped)]


class _TipVerdict(typing.NamedTuple):
    """What the bus validator says about one rendered cards block at the bus tip (_bus_validator_against_tip)."""
    other: bool      # refused against the tip alone, for a reason the guard does not name itself and that is not the roster's
    dup_tip: bool    # it repeats a card id the tip holds
    kept: bool       # the drain's sequential run appends it: no error against the tip plus the blocks kept before it
    # (no-card id, index of the kept block before it that holds the id) for each clash of a block the tip alone would take
    no_card: tuple[tuple[str, int], ...]
    off_roster: bool = False   # its `applies` names no member of the tip's roster, so no run of the drain ever appends it


def _bus_validator_against_tip(tip_text: str, project: str, blocks: list[str], spec_files: list[str],
                               stripped: frozenset[str]) -> tuple[bool, list[_TipVerdict]]:
    """(whether the drain finds the tip's cards file already refused, a _TipVerdict for each rendered cards block, in the drain's
    order). Blocks are appended by append_block_to_file's separator and line-ending rule (`tip_text` holds the tip's own endings:
    sol r10 B2), and the vendored validator reads each whole file with the tip's own roster (fleetMembers over the bare names of
    `spec_files`, the files under specs/ at the tip, as busMembers lists them: 52f1ffb5 A3, sol r10 B1); an error on one of the
    block's own rows is the block's (8214b669 A3: a `no-card:` id the tip already holds). `other` and `dup_tip` are read against
    the tip ALONE: rows added before a block only add errors to it, so a block refused there is refused whatever the drain kept
    (68123c08 A1). `kept` and `no_card` replay the drain's invalid_cards: each block against the tip plus the blocks kept before
    it (52f1ffb5 A2). A tip the validator refuses gets every card refused CARD_INVALID_UNATTRIBUTED (68123c08 A2), but only once
    the file with every block appended is refused too: the drain validates that file first, and appending can complete a tip that
    ends in a lone CR (52f1ffb5 A4). With no node nothing is refused and every block is kept (fail closed). Pinned against the
    drain's own composition by test_r7_a3_the_tip_verdict_is_exact_and_never_suppresses_a_block_the_drain_would_append."""
    import tempfile
    node = shutil.which("node")
    if node is None:
        return False, [_TipVerdict(False, False, True, ())] * len(blocks)
    script = (f"import {{ readFileSync }} from 'node:fs'; import {{ parseCardsFile }} from '{VALIDATE_CARDS_MJS.as_uri()}';\n"
              f"import {{ fleetMembers }} from '{FLEET_MEMBERSHIP_MJS.as_uri()}';\n"
              "const [tip, project, blocks, specFiles] = JSON.parse(readFileSync(0, 'utf8'));\n"
              # bare names, as the drain's busMembers hands them over: a full path keeps a leading space the trim would drop
              "const roster = fleetMembers(specFiles.map((path) => path.slice(path.lastIndexOf('/') + 1)));\n"
              "const errorsOf = (text) => parseCardsFile(text, project, roster).errors;\n"
              "const dup = (e) => e.reason.startsWith('duplicate card id');\n"
              "const offRoster = (e) => e.reason.startsWith('applies names ');\n"
              # append_block_to_file: a file holding CR LF takes CR LF separators and a CR LF block
              "const eolOf = (text) => (text.includes('\\r\\n') ? '\\r\\n' : '\\n');\n"
              "const spaced = (text) => { const eol = eolOf(text);\n"
              "  return text + (text === '' || text.endsWith(eol + eol) ? '' : text.endsWith(eol) ? eol : eol + eol); };\n"
              "const appended = (text, block) => spaced(text) + (eolOf(text) === '\\n' ? block : block.replaceAll('\\n', '\\r\\n'));\n"
              "const startAfter = (text) => spaced(text).split('\\n').length;\n"
              "const firstAt = (e) => Number(/\\(first at line (\\d+)\\)$/.exec(e.reason)[1]);\n"
              "const refused = (text) => errorsOf(text).length > 0;\n"
              "const tipRefused = refused(tip) && refused(blocks.reduce((text, block) => appended(text, block), tip));\n"
              "const start = startAfter(tip);\n"
              "let file = tip;\n"
              "const kept = [];\n"   # [block index, its first row in `file`]
              "process.stdout.write(JSON.stringify([tipRefused, blocks.map((block, index) => {\n"
              "  const own = errorsOf(appended(tip, block)).filter((e) => e.line >= start);\n"
              "  const here = startAfter(file);\n"
              "  const run = errorsOf(appended(file, block)).filter((e) => e.line >= here);\n"
              "  const noCard = own.length ? [] : run.filter((e) => e.reason.startsWith('duplicate no-card ') && firstAt(e) < here)\n"
              "    .map((e) => [e.reason.split(' ')[2], kept.filter(([, row]) => row <= firstAt(e)).pop()[0]]);\n"
              "  if (run.length === 0) { kept.push([index, here]); file = appended(file, block); }\n"
              "  return [own.some((e) => !dup(e) && !offRoster(e)), own.some((e) => dup(e) && firstAt(e) < start),\n"
              "          run.length === 0, noCard, own.some(offRoster)];\n"
              "})]));\n")
    env = {k: v for k, v in os.environ.items() if k.upper() not in stripped}
    with tempfile.TemporaryDirectory(prefix="outbox-guard-node-cwd-") as child_cwd:
        result = subprocess.run([node, "--input-type=module", "-e", script], input=json.dumps([tip_text, project, blocks, spec_files]),
                                capture_output=True, text=True, encoding="utf-8", timeout=180, env=env, cwd=child_cwd)
    assert result.returncode == 0, f"the vendored bus validator did not run: {result.stderr[:400]}"
    tip_refused, verdicts = json.loads(result.stdout)
    assert type(tip_refused) is bool and len(verdicts) == len(blocks) and all(
        len(v) == 5 and all(type(b) is bool for b in (*v[:3], v[4])) and isinstance(v[3], list) for v in verdicts), result.stdout[:400]
    return tip_refused, [_TipVerdict(other, dup_tip, kept, tuple((i, holder) for i, holder in no_card), off_roster)
                         for other, dup_tip, kept, no_card, off_roster in verdicts]


def _drain_admits(module, it: dict) -> bool:
    """Whether doctrine_outbox.drain, configured as `module`, gets past its refusals for this loaded item (the ones it makes
    before a `published_as` claim is set aside or a key rendered): a loader error, a PENDING source commit, an unratified ruling,
    or a body, name or commit message the Law-4 screen refuses (adversary 0ef79dc9 A3). Deny terms are machine-local and only
    refuse more, so none are passed: an item they would refuse still counts (fail closed). An item refused here never reaches
    the bus, so it is nobody's duplicate either (adversary 258f9418 A1)."""
    if "error" in it or it["source_commit"] == "PENDING":
        return False
    item, meta = it["item"], it["item"]["meta"]
    if meta["kind"] == "ruling" and not meta.get("ratified_by"):
        return False
    name_slug = it["name"][:-3] if it["name"].endswith(".md") else it["name"]
    message = f"outbox({module.PROJECT}): {name_slug} -> {meta['target']}\n\nDoctrine-Export: outbox\n"
    try:
        for text in (item["body"], it["name"], message):
            module.screen_law4(text, [])
    except module.Refusal:
        return False
    return True


def _drain_would_offer(module, it: dict) -> bool:
    """Whether the drain, configured as `module`, would make this loaded item a candidate to append: it gets past the refusals
    (_drain_admits) and carries no `published_as` claim (verified, never appended)."""
    return _drain_admits(module, it) and "published_as" not in it["item"]["meta"]


def _outbox_versions_since(mod, repo: Path, sha: str, since: int, carriers: dict[str, list[str]] | None = None) -> list[str]:
    """The outbox versions the drain could have published after `since`, each named by the newest first-parent commit that
    touched the outbox at or before the commit carrying it: for EVERY first-parent commit of `sha` from the tip down to the
    OLDEST one dated after `since` (one that did not touch the outbox still carries its ancestor's version: adversary df8c3bdc
    A2), whatever the dates of the commits between (one that reached the line after a commit dated past `since` may have been
    drained after it, its own old date notwithstanding: 8214b669 A1), plus the version the commit just below that oldest one
    carries (the tip's alone when no commit is dated after `since`). Commit times need not fall along the line, so none of this
    stops at the first old one (82669b17 A2). Newest first."""
    # a commit that changes the config changes what the drain reads from the same outbox bytes (sent_dir, law4_extra...), so it
    # starts a version too, and each version is read under its own committed config (adversary 0ef79dc9 A1)
    touching = mod.git(repo, "log", "--first-parent", "--format=%H", sha, "--", mod.OUTBOX_DIR, mod.CONFIG_NAME).split()
    line = [r.split() for r in mod.git(repo, "log", "--first-parent", "--format=%H %ct", sha).splitlines() if r.strip()]
    # The guard asks only for a sha whose outbox holds a pending item, so its first-parent line and the outbox's own history are
    # never empty: an empty read is a read that failed, never "no version since" (the old grep rc assert's job; hub ruling
    # HUB-TICK 20261216T1900Z).
    assert touching and line, (f"git log --first-parent {sha[:12]} read {len(line)} commits, {len(touching)} of them touching "
                               f"{mod.OUTBOX_DIR}: an unread history is not an unchanged key")
    touched = set(touching)
    carried: dict[str, str | None] = {}
    last: str | None = None
    for commit_sha, _ct in reversed(line):
        last = commit_sha if commit_sha in touched else last
        carried[commit_sha] = last
    versions: list[str] = []
    # the window is a stretch of the line by position, never a filter by date (8214b669 A1): the tip down to the oldest commit
    # dated after `since`, plus the one just below it (the baseline; with none dated after `since`, the tip alone)
    oldest_new = max((i for i, (_c, ct) in enumerate(line) if int(ct) > since), default=-1)
    for commit_sha, _ct in line[:oldest_new + 2]:
        version = carried[commit_sha]
        if version is not None and version not in versions:
            versions.append(version)
        if version is not None and carriers is not None:
            # every commit of the window that carries the version: the drain may run at any of them (adversary 6a3d07fb A1)
            carriers.setdefault(version, []).append(commit_sha)
    return versions


def _tool_may_run_at(module, repo: Path, commit_sha: str) -> bool:
    """False only when the drain's own preflight (require_tool_at_ref) finds no tool at `commit_sha` under the tool_rel `module`
    is configured with, so it answers TOOL_ABSENT_AT_REF there and publishes nothing (adversary b8f7e762 A7). The tool is read as
    the drain reads it, `git cat-file -e <commit>:<tool_rel>`, never through a pathspec listing: a Windows pathspec reads `\\` as
    `/` and lists a tool the drain's read does not find, and a leading `/` fails the listing outright (8214b669 A2). When that
    read fails, it is absence only if every tree of the commit reads (a recursive listing, which raises GitError when one does
    not) and the name resolves to no entry (`rev-parse --verify`, which walks the same trees without reading the blob); a name
    that resolves to a blob that does not read is a read failure and raises: a failed read is never absence (6a3d07fb A7). Under
    a tool_pin the tool is the pin runner plus a pins file naming the pin, so both are read that way and the drain's own check
    (_require_pin_at_ref) judges the pins file once both are known to read (52f1ffb5 A5). Pinned against the drain's preflight by
    test_r7_a2_the_tool_check_answers_as_the_drains_preflight_on_generated_spellings and
    test_r9_a5_the_pin_check_answers_as_the_drains_preflight_on_every_pins_file."""
    def reads(rel: str) -> bool:
        spec = f"{commit_sha}:{rel}"
        if module.git_try(repo, "cat-file", "-e", spec)[0] == 0:
            return True
        module.git(repo, "ls-tree", "-r", "-t", "-z", "--name-only", commit_sha)
        if module.git_try(repo, "rev-parse", "--verify", "--quiet", spec)[0] == 0:
            raise module.GitError(f"git cat-file -e {spec} (in {repo}): the tree names {rel} but its object does not read")
        return False

    if not module.TOOL_PIN:
        return reads(module.TOOL_REL)
    if not (reads(module.PIN_RUNNER_REL) and reads(module.PINS_REL)):
        return False
    module.git(repo, "show", f"{commit_sha}:{module.PINS_REL}")   # its bytes read too, or GitError: never "names no such pin"
    try:
        module._require_pin_at_ref(repo, commit_sha)
    except module.Unknown:
        return False
    return True


def _ids_rekeyed_since(mod, repo: Path, sha: str, pending: dict[str, str], since: int) -> dict[str, str]:
    """{card id: why} for each id in `pending` ({id: the key the drain renders for it now}) that some outbox cards item carried
    under a DIFFERENT key in a version the drain could have published after `since` (_outbox_versions_since). Each version is
    read with the drain's own loader (mod.load_outbox_items), so the drain's exclusions hold (kernel-filing, README, a bad item
    name, a sent dir: df8c3bdc A3), a blob that does not read raises GitError instead of reading as no hit (df8c3bdc A1,
    82669b17 A4), paths are NUL-delimited (df8c3bdc A7) and no id travels on a command line (82669b17 A8, df8c3bdc A9). An item
    another target holds (82669b17 A3), one the drain refuses, and a `published_as` retirement (the drain verifies those, never
    appends them) carry no card. Read by id, not by path, so a card re-filed at a new path is seen; card_ids reads each heading
    as the bus validator does, so `##  id` is the same card (82669b17 A1)."""
    stale: dict[str, str] = {}
    rekeyed: list[tuple[list[str], str, str, str]] = []   # (ids carried under another key, where, project, the rendered block)
    head_cfg = mod.cat_file_blob(repo, sha, mod.CONFIG_NAME)
    modules: dict[bytes, object] = {head_cfg: mod}
    carriers: dict[str, list[str]] = {}
    for version in _outbox_versions_since(mod, repo, sha, since, carriers):
        # the version under the config committed with it (adversary 0ef79dc9 A1): `mod` itself when the bytes are sha's
        raw = mod.cat_file_blob(repo, version, mod.CONFIG_NAME)
        vmod = modules[raw] if raw in modules else modules.setdefault(raw, _configured_module(mod, raw, f"{version[:12]}:{mod.CONFIG_NAME}"))
        # the versions are named by commits touching TODAY's outbox_dir or the config, so a version whose config reads another
        # outbox_dir has commits this walk cannot see (one touching only that dir): unknown, never clean (adversary dace482c A1)
        assert vmod.OUTBOX_DIR == mod.OUTBOX_DIR, (
            f"{mod.CONFIG_NAME} at {version[:12]} sets outbox_dir {vmod.OUTBOX_DIR!r}, not {mod.OUTBOX_DIR!r}: the versions after the "
            f"snapshot are unknown; set FACTORY_BUS_CLONE, or refresh {BUS_CARD_IDS_FIXTURE.name}")
        # the drain's own preflight, under that version's config: at a commit whose tree holds no tool it publishes nothing
        # (b8f7e762 A7), so a version counts when ANY window commit carrying it holds the tool; one that restores only the tool
        # file carries the version on (adversary 6a3d07fb A1), and a listing that fails raises (6a3d07fb A7)
        if not any(_tool_may_run_at(vmod, repo, carrier) for carrier in carriers[version]):
            continue
        items = vmod.load_outbox_items(repo, version)
        # every version is read whole or not at all: the loader raises GitError on a blob that does not read, and anything but a
        # list back is a read that did not happen (the old unread-blob assert's job; hub ruling HUB-TICK 20261216T1900Z)
        assert isinstance(items, list), f"the outbox at {version[:12]} did not read ({items!r}): an unread version is not an unchanged key"
        for it in items:
            # bound for the cards file this guard judges, under that version's config too (adversary dace482c A4), as the bus
            # checkout's filesystem names that file: specs/mlv-app/CARDS.md is cards.md on a case-insensitive volume (258f9418 A2)
            if not _drain_would_offer(vmod, it) or not _same_bus_file(it["item"]["meta"]["target"], mod.CARDS_TARGET):
                continue
            key, block = vmod.render_block(it["item"], it["source_commit"], vmod.PROJECT)
            ids = [card_id for card_id in card_ids(it["item"]["body"], vmod._JS_WS_CHARS) if card_id in pending and key != pending[card_id]]
            if ids:
                rekeyed.append((ids, f"{it['path']} at {version[:12]} carried it under key {key}", vmod.PROJECT, block))
    # a version whose own rows the bus validator refuses was never published by the drain, so it is no evidence that the bus
    # holds the id (adversary 258f9418 A3, b8f7e762 A3); without node it counts (fail closed)
    refused = _bus_validator_refuses([(project, block) for _ids, _why, project, block in rekeyed], mod.CARD_VALIDATOR_STRIPPED_ENV)
    for (ids, why, _project, _block), never_published in zip(rekeyed, refused):
        for card_id in ids:
            if not never_published and card_id not in stale:
                stale[card_id] = f"{why}, not {pending[card_id]}"
    return stale


def tracked_card_id_problems(mod, repo: Path, ref: str, on_bus: dict[str, dict], bus_keys: set[str], *,
                             retired: dict[str, tuple[str, tuple[str, ...]]], snapshot_ct: int | None,
                             clone: str = "", tip: str = "", tip_text: str | None = None,
                             spec_files: list[str] | None = None) -> list[str]:
    """_tracked_card_id_problems_in_env with every git the tool runs for it (project reads and verify_published_as's clone reads)
    under the guard's git environment (_guard_git_environ), whoever calls it: a refs/replace object cannot swap the tree it
    judges (adversary df8c3bdc A10) and a configured trace2 target gets no trace (A11)."""
    with _guard_git_environ():
        return _tracked_card_id_problems_in_env(mod, repo, ref, on_bus, bus_keys, retired=retired, snapshot_ct=snapshot_ct,
                                                clone=clone, tip=tip, tip_text=tip_text, spec_files=spec_files)


def _tracked_card_id_problems_in_env(mod, repo: Path, ref: str, on_bus: dict[str, dict], bus_keys: set[str], *,
                                     retired: dict[str, tuple[str, tuple[str, ...]]], snapshot_ct: int | None,
                                     clone: str = "", tip: str = "", tip_text: str | None = None,
                                     spec_files: list[str] | None = None) -> list[str]:
    """Each committed cards item on `ref` the drain would refuse as a duplicate card id, named: an id two cards share (in two
    items or one), or an item with no `published_as` whose key is not on the bus while one of its ids is (the drain would append
    it again). A `published_as` is admitted only on an item `retired` lists with that exact claim and id list (B1), and must name
    the bus commit that first added EVERY id the item carries (first_in, fixture or clone-derived; A2, B3, B4); an unknown first_in
    is refused, never skipped. Offline (`snapshot_ct` set), an item whose ids the fixture lacks is FRESHNESS_UNKNOWN when any of
    them was carried under another key on the drain's first-parent line after the snapshot (B2, A2): the drain may have published
    that version since. What offline CANNOT see: a card put on the bus after the snapshot by anything but this line (by hand, or
    by a drain of another branch) under an id a tracked, never-re-keyed item also carries, whenever that item was committed;
    FACTORY_BUS_CLONE sees it, and the drain's own validator refuses it before any push (pinned by
    test_a_card_hand_published_after_the_snapshot_is_the_clone_route_s_and_the_offline_limit_is_pinned).
    `ref` is resolved once, so every read is of one commit (A10). On the clone route `tip_text` is the cards file at the bus tip
    and `spec_files` the files under its specs/ (the roster): a block the bus validator refuses against the tip for another reason
    (a `no-card:` id the tip holds) never appends, so it shares no id (adversary 8214b669 A3, _bus_validator_against_tip), and a
    tip the validator already refuses raises (68123c08 A2); offline (None) the tip's rows are unknown and such a block still
    counts (fail closed). A block the drain drops supplies no id to a later one (52f1ffb5 A2). Where one is dropped for a
    `no-card:` id an earlier item holds and a later item shares a card id with it, that no-card id is what is named
    (DUPLICATE_NO_CARD_IN_OUTBOX): were the earlier item already sent (the sent ledger is machine-local), the drain would keep the
    dropped block and refuse the later one, so the set never passes. Unparseable items are other tests' business."""
    assert tip_text is None or spec_files, "the tip's cards file is judged with the tip's roster: spec_files is the listing of its specs/"
    seen: dict[str, str] = {}
    beside: dict[str, str] = {}   # {card id: the problem} for each id of a block dropped for a no-card id an earlier item holds
    problems: list[str] = []
    sha = mod.git(repo, "rev-parse", "--verify", f"{ref}^{{commit}}")
    # the answer is for the committed revision, so the config the tool was loaded from must be that revision's config: a
    # working-tree edit (say outbox_dir pointed at an empty directory) would otherwise read no items at all (adversary 82669b17 A5)
    # The module's LIVE configuration is compared, not the file on disk now, so a config restored after loading cannot pass, and
    # the committed bytes are read as the tool reads a config (utf-8-sig, so a BOM is admitted) (adversary df8c3bdc A4).
    # The committed bytes are parsed by the tool's own load_config and the whole configured state is compared, Law-4 screen
    # included (adversary 0ef79dc9 A5).
    head_cfg = mod.cat_file_blob(repo, sha, mod.CONFIG_NAME)
    assert head_cfg, f"{mod.CONFIG_NAME} does not read at {sha[:12]}: an absent config is not the live one"
    committed = _configured_module(mod, head_cfg, f"{sha[:12]}:{mod.CONFIG_NAME}")
    live, want = _configured_state(mod), _configured_state(committed)
    differ = sorted(n for n in set(live) | set(want) if live.get(n) != want.get(n))
    assert not differ, (f"the tool is not configured as the {mod.CONFIG_NAME} committed at {sha[:12]}: "
                        + "; ".join(f"{n} is {live.get(n)!r}, committed {want.get(n)!r}" for n in differ)[:2000])
    # A shallow checkout reads its boundary commit as a PENDING card's source commit, so its keys are not the drain's: refused
    # on either route (adversary 0ef79dc9 A4), and offline an item's history is unknown, not unchanged.
    shallow = mod.git(repo, "rev-parse", "--is-shallow-repository")
    assert shallow == "false", f"{repo} is a shallow clone ({shallow!r}): an item's history is unknown, not unchanged"
    # the drain's own preflight at the judged commit (a tool_pin with no pin entry, an absent tool or outbox): Unknown there
    # publishes nothing, so no item can be judged a duplicate; the guard fails instead of naming one (adversary 6a3d07fb A2)
    try:
        mod.require_tool_at_ref(repo, sha)
    except mod.Unknown as e:
        raise AssertionError(f"the drain answers Unknown at {sha[:12]} ({e}): it would publish nothing, so no card can be judged") from e
    pending: dict[str, tuple[str, str]] = {}
    # (item, (key, block) when the drain would offer it for the cards file, else None), in the drain's own order
    entries = [(it, mod.render_block(it["item"], it["source_commit"], mod.PROJECT)
                if _drain_would_offer(mod, it) and _same_bus_file(it["item"]["meta"]["target"], mod.CARDS_TARGET) else None)
               for it in mod.load_outbox_items(repo, sha) if "error" not in it]
    # the drain's validator refuses a block on its own rows before any append, whatever it is appended to (b8f7e762 A1)
    verdicts = iter(_bus_validator_verdicts([(mod.PROJECT, rendered[1]) for _it, rendered in entries if rendered is not None],
                                            mod.CARD_VALIDATOR_STRIPPED_ENV))
    # on the clone route, the candidates the drain validates against the tip (an offered block whose key the bus does not hold):
    # one the validator refuses against the tip alone appends nothing either (adversary 8214b669 A3, 68123c08 A1)
    offered = [(it["path"], rendered[1]) for it, rendered in entries if rendered is not None and rendered[0] not in bus_keys]
    tip_refused, on_tip = (_bus_validator_against_tip(tip_text, mod.PROJECT, [block for _path, block in offered], spec_files,
                                                      mod.CARD_VALIDATOR_STRIPPED_ENV)
                           if tip_text is not None and offered else (False, [_TipVerdict(False, False, True, ())] * len(offered)))
    # the drain then refuses every card CARD_INVALID_UNATTRIBUTED, so none can be judged a duplicate (68123c08 A2)
    assert not tip_refused, (f"the bus validator already refuses the tip's cards file ({tip[:12] or 'tip'}): the drain would publish "
                             f"no card into it, so no card can be judged; repair the bus file first")
    against_tip = iter(on_tip)
    for it, rendered in entries:
        refused_alone, own_duplicate = next(verdicts) if rendered is not None else (False, False)
        on_this_tip = _TipVerdict(False, False, True, ())
        if rendered is not None and rendered[0] not in bus_keys:
            on_this_tip = next(against_tip)
            refused_alone = refused_alone or on_this_tip.other
        item = it["item"]
        claim = item["meta"].get("published_as")
        # the cards file as the bus checkout's filesystem names it (adversary 258f9418 A2, applied here as in the version walk)
        to_cards = _same_bus_file(item["meta"]["target"], mod.CARDS_TARGET)
        if claim and not to_cards:
            # a claim on any target is a retirement too; RETIRED_CARDS lists cards only (A4)
            problems.append(f"PUBLISHED_AS_NOT_A_LISTED_RETIREMENT {it['path']} claims {claim} on {item['meta']['target']}: published_as "
                            f"is admitted only on an item RETIRED_CARDS lists")
        if not to_cards:
            continue
        ids = card_ids(item["body"], mod._JS_WS_CHARS)
        # only an item the drain would APPEND shares an id: one it refuses (Law-4, PENDING, unratified: 258f9418 A1; a block the
        # validator refuses on its own rows: b8f7e762 A1), a `published_as` retirement (verified, never appended) and one whose
        # key the bus already holds (already sent: b8f7e762 A2) append nothing. Two cards of one appended item sharing an id
        # are still named (the validator refuses that block, and refused_alone leaves that flag out on purpose).
        appends = rendered is not None and not refused_alone and rendered[0] not in bus_keys
        # a block the validator refuses for an id the guard names itself (one the bus holds, or one the block holds twice) is
        # never appended, so its other ids share nothing with a later item: it is checked against itself only (68123c08 A8)
        named_itself = own_duplicate or on_this_tip.dup_tip or any(card_id in on_bus for card_id in ids)
        # likewise one the tip's roster refuses: it never appends, so it is half of no pair with another item (sol r10 B4)
        holders = {} if named_itself or on_this_tip.off_roster else dict(seen)
        for card_id in ids if appends else ():
            if card_id in holders:
                problems.append(f"DUPLICATE_CARD_ID_IN_OUTBOX [{card_id}] {holders[card_id]} and {it['path']}")
                named_itself = True
            elif card_id in beside and not (named_itself or on_this_tip.off_roster) and beside[card_id] not in problems:
                problems.append(beside[card_id])
            holders.setdefault(card_id, it["path"])
        # only a block the drain keeps supplies its ids to a later one: not one just named, nor one its sequential run drops for
        # the roster or a no-card id (52f1ffb5 A2, A3)
        if appends and not named_itself and on_this_tip.kept:
            seen = holders
        elif appends and not named_itself and on_this_tip.no_card:
            no_card, holder = on_this_tip.no_card[0]
            for card_id in ids:
                beside.setdefault(card_id, f"DUPLICATE_NO_CARD_IN_OUTBOX [{no_card}] {offered[holder][0]} and {it['path']}: the drain drops the "
                                           f"second, whose [{card_id}] a later item also carries")
        if claim:
            if retired.get(it["path"]) != (claim, tuple(ids)):
                problems.append(f"PUBLISHED_AS_NOT_A_LISTED_RETIREMENT {it['path']} claims {claim} for {ids}: published_as is admitted "
                                f"only on an item RETIRED_CARDS lists with that claim and those ids")
            # a claim is about the bus history: a card the tip has since removed keeps its first addition (52f1ffb5 A6)
            first_added = getattr(on_bus, "first_added", {})
            for card_id in ids:
                first_in = on_bus[card_id].get("first_in") if card_id in on_bus else first_added.get(card_id)
                if card_id not in on_bus and card_id not in first_added:
                    problems.append(f"PUBLISHED_AS_ID_NOT_ON_BUS [{card_id}] {it['path']} (refresh {BUS_CARD_IDS_FIXTURE.name} if it is "
                                    f"newer; a card the bus removed is listed in its removed_cards)")
                elif first_in is None:
                    problems.append(f"PUBLISHED_AS_FIRST_ADDITION_UNKNOWN [{card_id}] {it['path']}: no commit on the bus history adds it")
                elif claim != first_in:
                    problems.append(f"PUBLISHED_AS_NOT_THE_PUBLISHING_COMMIT [{card_id}] {it['path']} claims {claim}; the bus added it in {first_in}")
            if tip:
                why = mod.verify_published_as(Path(clone), tip, item)
                if why is not None:
                    problems.append(f"PUBLISHED_AS_UNVERIFIED {it['path']}: {why}")
            continue
        if rendered is None or refused_alone:
            # the drain refuses it before it renders a key (adversary dace482c A2), or its validator refuses the block on its own
            # rows (b8f7e762 A1): either way it never reaches the append
            continue
        key = rendered[0]
        if key in bus_keys:
            continue
        for card_id in ids:
            if card_id in on_bus:
                problems.append(f"CARD_ID_ALREADY_ON_BUS [{card_id}] {it['path']} key={key} (bus keys {on_bus[card_id]['keys']}): the drain "
                                f"would append it again and the bus validator refuses a duplicate card id")
        if snapshot_ct is not None and ids and not any(i in on_bus for i in ids):
            pending[it["path"]] = (key, ids)
    if pending:
        current = {card_id: key for key, ids in pending.values() for card_id in ids}
        stale = _ids_rekeyed_since(mod, repo, sha, current, snapshot_ct - BUS_SNAPSHOT_SKEW_SEC)
        for path, (key, ids) in pending.items():
            for card_id in ids:
                if card_id in stale:
                    problems.append(f"CARD_FRESHNESS_UNKNOWN [{card_id}] {path}: {stale[card_id]}, after the fixture's snapshot; the bus "
                                    f"may have published that version since. Set FACTORY_BUS_CLONE, or refresh {BUS_CARD_IDS_FIXTURE.name}")
    return problems


def test_no_tracked_card_reappends_a_card_id_the_bus_already_holds(monkeypatch):
    """Guard of DOCTRINE-OUTBOX-DUPLICATE-CARD-IDS-1: the drain's duplicate-card-id refusal, run over the committed
    doctrine-outbox/ tree (HEAD) against the bus's card ids. RED on a2469c5c (three edited, already-published cards). No
    inherited GIT_* variable reaches any git the guard runs, the tool's included (A5), and every one runs under GUARD_GIT_ENV: none
    lazy-fetches (A7), follows a replace ref or writes a trace (df8c3bdc A10, A11). A partial project clone on a git too old to
    honour GIT_NO_LAZY_FETCH is refused by the tool's own check before any read (df8c3bdc A5 sibling)."""
    for name in [k for k in os.environ if k.upper().startswith("GIT_")]:
        monkeypatch.delenv(name)
    for name, value in GUARD_GIT_ENV.items():
        monkeypatch.setenv(name, value)
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    # a git too old to honour GIT_NO_LAZY_FETCH (or of unknown version) could lazy-fetch into a partial project clone, so such a
    # clone is refused; a promisor flag git reads as false is no partial clone (adversary 0ef79dc9 A7, read as the bus clone is)
    version = mod.parse_git_version(mod.git_version_text())
    if version is None or version < mod.NO_LAZY_FETCH_MIN_GIT:
        project_cfg = _bus_git(str(REPO_ROOT), "config", "--list", "-z")
        assert project_cfg is not None and not _partial_clone_rows(_config_records(project_cfg)), (
            f"{REPO_ROOT} is a partial clone (or its config does not read) and git {version} may lazy-fetch into it")
    clone = os.environ.get("FACTORY_BUS_CLONE", "")
    on_bus, bus_keys, tip, snapshot_ct = _bus_cards_on_record(mod, clone=clone)
    # on the clone route, each block is judged against the tip's cards file (the reader proved it a regular file at the
    # fixture's path, which is the cards_target), as far as the drain's invalid_cards is sure to (8214b669 A3, 68123c08 A1)
    tip_text = _bus_tip_cards_text(clone, tip, load_bus_card_ids_fixture()["path"]) if tip else None
    assert tip_text is not None or not tip, f"FACTORY_BUS_CLONE={clone!r}: the tip {tip[:12]} cards file does not read"
    problems = tracked_card_id_problems(mod, REPO_ROOT, "HEAD", on_bus, bus_keys, retired=RETIRED_CARDS,
                                        snapshot_ct=snapshot_ct, clone=clone, tip=tip, tip_text=tip_text,
                                        spec_files=_bus_spec_files(clone, tip) if tip else None)
    assert not problems, "\n".join(problems)


def test_the_card_id_readers_match_the_bus_validator_on_adversary_inputs():
    """Adversary pass ec916998: A3 a heading ending in U+FEFF is the same id (JS trim); A5 a key in a lower-case note label is
    still on the bus (the drain tests `outbox:<key>` anywhere); A1 every `## ` row of an item body is a card id; A4 a clone whose
    newer master cannot be read fails, never reads as empty; A6 a malformed manifest fails."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    ws = mod._JS_WS_CHARS
    cards, keys = bus_card_keys("# Cards\n## mlv-app/feff-probe﻿\nrule: a rule\n- **outbox:** outbox:d210bb12bedccd54 mlv-app:111111111111\n", ws)
    assert cards == {"mlv-app/feff-probe": ["d210bb12bedccd54"]} and keys == {"d210bb12bedccd54"}
    assert card_ids("## mlv-app/new-first\nrule: a\n## mlv-app/one-config-driven-doctrine-outbox-exercise-3\nrule: b\n", ws) == [
        "mlv-app/new-first", "mlv-app/one-config-driven-doctrine-outbox-exercise-3"]
    meta = load_bus_card_ids_fixture()
    fake_meta, bus = _fake_bus(meta)
    with pytest.raises(AssertionError, match="neither origin/master nor master"):
        _bus_cards_on_record(mod, fake_meta, "clone", bus)
    bus.tip_text = bus.pinned + "\n## mlv-app/new-first\nrule: a\n"
    bus.history += f"commit {'f' * 40}\n+## mlv-app/new-first\n"
    on_bus, _keys, tip, snapshot_ct = _bus_cards_on_record(mod, fake_meta, "clone", bus)
    assert on_bus["mlv-app/new-first"] == {"keys": [], "first_in": "f" * 40} and tip == bus.tip and snapshot_ct is None
    for bad in ({"bus_sha": ""}, {"path": "TRAPS.md"}, {"sha256_lf": None}, {"bus_committed_at": "1797409026"}, {"bus_committed_at": None}):
        with pytest.raises(AssertionError):
            _bus_cards_on_record(mod, {**meta, **bad}, "")


class _FakeBus:
    """A bus clone as _bus_cards_on_record reads it through its run_git seam: the cards file at bus_sha and at the tip, bus_sha's
    commit time, the tip ref, and `git log -p` of the file."""

    def __init__(self, meta: dict, pinned: str, history: str):
        self.meta, self.pinned, self.history = meta, pinned, history
        self.tip, self.tip_text, self.ct, self.tip_contains_snapshot = "9" * 40, None, str(meta["bus_committed_at"]), True
        self.config, self.refs, self.unresolvable = "core.bare=false\n", None, set()

    def __call__(self, _clone: str, *args: str) -> str | None:
        if args[0] == "config":   # `config` holds --list rows; -z frames each as key LF value NUL (a bare key: key NUL)
            if "-z" not in args:
                return self.config
            return "".join(k + s.replace("=", "\n") + v + "\0" for k, s, v in (r.partition("=") for r in self.config.split("\n") if r))
        if args[0] == "symbolic-ref":
            return None   # no symbolic origin/master: the fake's refs are plain refs
        if args[0] == "ls-tree":   # the tip's entry for the cards file (tip_entry: mode and type)
            return f"{getattr(self, 'tip_entry', '100644 blob')} {'0' * 40}\t{args[-1]}\n" if self.tip_text is not None else None
        # the tip holds the vendored card validator unless a test sets tip_validator: None for no validator, or another text
        validator = {f"{self.tip}:tools/validate-cards.mjs": getattr(self, "tip_validator", VALIDATE_CARDS_MJS.read_text(encoding="utf-8")),
                     f"{self.tip}:{FLEET_MEMBERSHIP_REL}": getattr(self, "tip_membership", FLEET_MEMBERSHIP_MJS.read_text(encoding="utf-8"))}
        if args[:2] == ("cat-file", "-e"):   # the drain's own existence read
            return "" if validator.get(args[2]) is not None else None
        if args[0] == "show" and args[1] in validator:
            return validator[args[1]]
        if "--git-path" in args:
            return None   # a fake has no files backend to look in
        if args[0] == "for-each-ref":
            if self.refs is not None:
                return "".join(f"{r}\n" for r in self.refs)
            return "refs/remotes/origin/master\n" if self.tip_text is not None else ""
        if args[0] == "merge-base":
            return "" if self.tip_contains_snapshot and args[-2:] == (self.meta["bus_sha"], self.tip) else None
        if args[:2] == ("show", "-s"):
            return self.ct if args[-1] == self.meta["bus_sha"] else None
        if args[0] == "show":
            return {f"{self.meta['bus_sha']}:{self.meta['path']}": self.pinned,
                    f"{self.tip}:{self.meta['path']}": self.tip_text}.get(args[1])
        if args[0] == "rev-parse":
            ref = args[-1].removesuffix("^{commit}")
            if "--symbolic-full-name" in args:   # the fake's refs are exact: a resolvable name is its own full name
                return ref + "\n" if self.tip_text is not None and ref not in self.unresolvable else None
        if args[0] == "show-ref":   # an exact, resolvable ref reads as the tip's object id
            return self.tip + "\n" if self.tip_text is not None and args[-1] not in self.unresolvable else None
        if args[0] == "rev-parse":
            ref = args[-1].removesuffix("^{commit}")
            return self.tip + "\n" if self.tip_text is not None and ref not in self.unresolvable else None
        if args[0] == "log":
            return self.history if self.tip_text is not None and self.tip in args else None
        raise AssertionError(f"unexpected bus read {args}")


def _fake_bus(meta: dict) -> tuple[dict, _FakeBus]:
    """A manifest and a fake bus that agree with it: every fixture card, its keys, and a history adding each in its first_in."""
    pinned = "\n".join(f"## {cid}\n" + "".join(f"- **Outbox:** outbox:{k} mlv-app:0\n" for k in v["keys"]) for cid, v in meta["cards"].items())
    history = "".join(f"commit {v['first_in']}\n+## {cid}\n" for cid, v in meta["cards"].items())
    fake_meta = {**meta, "sha256_lf": hashlib.sha256(pinned.encode("utf-8")).hexdigest()}
    return fake_meta, _FakeBus(fake_meta, pinned, history)


EX3 = "mlv-app/one-config-driven-doctrine-outbox-exercise-3"
MF1 = "mlv-app/one-config-driven-doctrine-outbox-markup-forms-1"


def test_the_fixture_is_refused_unless_its_bytes_are_the_pinned_ones():
    """Sol r1 B3 offline: the fixture with exercise-3's first_in rewritten to 918e8e40 (a real bus commit that did not add it),
    or with an all-zero sha256_lf, is refused before any check reads it; the shipped bytes load."""
    raw = BUS_CARD_IDS_FIXTURE.read_bytes()
    assert load_bus_card_ids_fixture(raw)["cards"][EX3]["first_in"] == "b9a45a7421924ae1557e03067abc82c8de217f91"
    false_first = raw.replace(b"b9a45a7421924ae1557e03067abc82c8de217f91", b"918e8e40316c84b47b77464e322927f824c12d7e", 1)
    zero_digest = re.sub(rb'"sha256_lf": "[0-9a-f]{64}"', b'"sha256_lf": "' + b"0" * 64 + b'"', raw)
    for bad in (false_first, zero_digest):
        assert bad != raw
        with pytest.raises(AssertionError, match="not the pinned BUS_CARD_IDS_FIXTURE_SHA256"):
            load_bus_card_ids_fixture(bad)


def test_a_clone_re_derives_every_first_in_and_refuses_a_false_one():
    """Sol r1 B3 with a clone: the fixture and the claim both naming the later tip 74c7b9df for exercise-3 are refused, because the
    clone's own history adds the card in b9a45a74; a bus_committed_at that is not bus_sha's commit time is refused too."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    cards = {**meta["cards"], EX3: {**meta["cards"][EX3], "first_in": "74c7b9dfa25b8902a6a8494cc0452f001f275be4"}}
    fake_meta, bus = _fake_bus({**meta, "cards": cards})
    bus.tip_text = bus.pinned
    bus.history = bus.history.replace("commit 74c7b9dfa25b8902a6a8494cc0452f001f275be4\n", "commit b9a45a7421924ae1557e03067abc82c8de217f91\n")
    with pytest.raises(AssertionError, match="fixture first_in is not the commit that first added the card"):
        _bus_cards_on_record(mod, fake_meta, "clone", bus)
    good_meta, good = _fake_bus(meta)
    good.tip_text = good.pinned
    assert _bus_cards_on_record(mod, good_meta, "clone", good)[0][EX3]["first_in"] == "b9a45a7421924ae1557e03067abc82c8de217f91"
    good.ct = str(meta["bus_committed_at"] + 1)
    with pytest.raises(AssertionError, match="bus_committed_at"):
        _bus_cards_on_record(mod, good_meta, "clone", good)


def test_a_clone_answers_from_its_tip_alone_and_only_when_the_tip_contains_the_snapshot():
    """Adversary c101e679 A3: a key or card the tip removed is not on the bus (no union with the snapshot); A6: a tip that does not
    contain bus_sha is refused, never used in place of the snapshot; A11: a key outside every card counts, and a fixture whose
    keys_outside_cards disagrees with the bus file is refused."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    gone_id = "mlv-app/near-realtime-pr-ask-ack-and-self-reply-filter"
    gone_key = "41a2088ed0793eeb"
    assert meta["cards"][gone_id]["keys"] == [gone_key]
    fake_meta, bus = _fake_bus(meta)
    bus.tip_text = bus.pinned.replace(f"- **Outbox:** outbox:{gone_key} mlv-app:0\n", "")
    on_bus, keys, _tip, _ct = _bus_cards_on_record(mod, fake_meta, "clone", bus)
    assert gone_key not in keys and on_bus[gone_id]["keys"] == [] and on_bus[gone_id]["first_in"] == meta["cards"][gone_id]["first_in"]
    bus.tip_text = bus.pinned.replace(f"## {gone_id}\n- **Outbox:** outbox:{gone_key} mlv-app:0\n", "")
    on_bus, keys, _tip, _ct = _bus_cards_on_record(mod, fake_meta, "clone", bus)
    assert gone_id not in on_bus and gone_key not in keys
    bus.tip_contains_snapshot = False
    with pytest.raises(AssertionError, match="does not contain the fixture's"):
        _bus_cards_on_record(mod, fake_meta, "clone", bus)
    # A11: the marker moved before the first heading is still on the bus, offline and on a clone
    loose_meta, loose = _fake_bus({**meta, "keys_outside_cards": [gone_key],
                                   "cards": {**meta["cards"], gone_id: {**meta["cards"][gone_id], "keys": []}}})
    loose.pinned = f"# Cards\n- **Outbox:** outbox:{gone_key} mlv-app:0\n" + loose.pinned
    loose_meta["sha256_lf"] = loose.meta["sha256_lf"] = hashlib.sha256(loose.pinned.encode("utf-8")).hexdigest()
    loose.tip_text = loose.pinned
    assert gone_key in _bus_cards_on_record(mod, loose_meta, "")[1]
    assert gone_key in _bus_cards_on_record(mod, loose_meta, "clone", loose)[1]
    with pytest.raises(AssertionError, match="keys_outside_cards does not match"):
        _bus_cards_on_record(mod, {**loose_meta, "keys_outside_cards": []}, "clone", loose)


def test_bus_first_added_reads_the_oldest_heading_row_of_the_file_history():
    """The derivation B3/B4 rest on: the first commit whose diff adds a `## ` row for the id, the row JS-trimmed; a later re-add,
    a removed row, a `+++` header and a context row are not additions."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    log = (f"commit {'1' * 40}\ndiff --git a/c.md b/c.md\n+++ b/c.md\n@@ -0,0 +1,2 @@\n+## mlv-app/a﻿\n+rule: x\n"
           f"commit {'2' * 40}\n-## mlv-app/a\n+## mlv-app/b\n"
           f"commit {'3' * 40}\n+## mlv-app/a\n ## mlv-app/c\n")
    assert bus_first_added(log, mod._JS_WS_CHARS) == {"mlv-app/a": "1" * 40, "mlv-app/b": "2" * 40}


def test_the_bus_git_reads_drop_every_inherited_git_variable(tmp_path, monkeypatch):
    """Sol r1 T-01: GIT_TRACE2_EVENT, GIT_DIR and any other GIT_* in the environment reach no bus read: the read runs in the
    clone it names and no trace file appears."""
    clone = tmp_path / "bus"
    subprocess.run(["git", "init", "-q", "-b", "master", str(clone)], check=True, capture_output=True, text=True)
    trace = tmp_path / "trace2.json"
    monkeypatch.setenv("GIT_TRACE2_EVENT", str(trace))
    monkeypatch.setenv("GIT_DIR", str(tmp_path / "nowhere"))
    monkeypatch.setenv("GIT_TRACE", str(tmp_path / "trace.txt"))
    assert sorted(k for k in _bus_git_env() if k.upper().startswith("GIT_")) == sorted(GUARD_GIT_ENV)
    assert _bus_git_env()["GIT_NO_LAZY_FETCH"] == "1" and _bus_git_env()["GIT_NO_REPLACE_OBJECTS"] == "1"
    assert (_bus_git(str(clone), "rev-parse", "--git-dir") or "").strip() == ".git"
    assert not trace.exists() and not (tmp_path / "trace.txt").exists()


def test_the_card_id_check_names_each_way_a_drain_would_duplicate_a_card(tmp_path):
    """The check above, on a throwaway project: a sent card left alone passes, an edited sent card and a second item with the
    same id are named, `published_as` on the edited card clears it, and a `published_as` for an id the bus lacks is named."""
    cfg = json.loads((REPO_ROOT / "doctrine-outbox.config.json").read_text(encoding="utf-8"))
    project = tmp_path / "project"
    subprocess.run(["git", "init", "-q", "-b", "master", str(project)], check=True, capture_output=True, text=True)
    commit(project, {cfg["tool_rel"]: "# the tool\n", "doctrine-outbox.config.json": json.dumps(cfg),
                     f"{cfg['outbox_dir']}/README.md": "# outbox\n"}, "init\n")
    mod = load_tool(project / "doctrine-outbox.config.json")

    def card(card_id: str, note: str = "", published_as: str = "") -> str:
        extra = f"published_as: {published_as}\n" if published_as else ""
        return (f"---\ntarget: {mod.CARDS_TARGET}\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n{extra}---\n"
                + _r6_valid_cards(f"## {mod.PROJECT}/{card_id}\nrule: a rule{note}.\n"))

    sent = f"{cfg['outbox_dir']}/20261001-sent.md"
    commit(project, {sent: card("sent-card")}, "file it\n")
    [it] = [i for i in mod.load_outbox_items(project, "HEAD") if i["path"] == sent]
    key, _block = mod.render_block(it["item"], it["source_commit"], mod.PROJECT)
    on_bus = {f"{mod.PROJECT}/sent-card": {"keys": [key], "first_in": "a" * 40}, f"{mod.PROJECT}/other": {"keys": ["0" * 16], "first_in": "c" * 40}}
    bus_keys = {key, "0" * 16}

    retired = {sent: ("a" * 40, (f"{mod.PROJECT}/sent-card",))}

    def codes(snapshot_ct: int | None = None) -> list[str]:
        return [p.split(" [")[0].split(" ")[0] for p in tracked_card_id_problems(
            mod, project, "HEAD", on_bus, bus_keys, retired=retired, snapshot_ct=snapshot_ct)]

    assert codes() == []

    commit(project, {sent: card("sent-card", " (edited after it was sent)")}, "edit\n")
    assert codes() == ["CARD_ID_ALREADY_ON_BUS"]

    commit(project, {sent: card("sent-card", " (edited after it was sent)", "a" * 40),
                     f"{cfg['outbox_dir']}/20261002-reuse.md": card("sent-card", " (a second item)")}, "retire, reuse\n")
    # the retirement is verified, never appended, so the reuse alone would append: named against the bus, not as an outbox pair
    # (adversary b8f7e762 A2: only an item the drain would append shares an id)
    assert codes() == ["CARD_ID_ALREADY_ON_BUS"]

    git(project, "rm", "-q", f"{cfg['outbox_dir']}/20261002-reuse.md")
    commit(project, {f"{cfg['outbox_dir']}/20261003-claim.md": card("never-sent", "", "b" * 40)}, "claim\n")
    assert codes() == ["PUBLISHED_AS_NOT_A_LISTED_RETIREMENT", "PUBLISHED_AS_ID_NOT_ON_BUS"]

    # A2: a claim naming a real bus commit that is not the one that added the card is named.
    git(project, "rm", "-q", f"{cfg['outbox_dir']}/20261003-claim.md")
    commit(project, {sent: card("sent-card", " (edited after it was sent)", "c" * 40)}, "wrong claim\n")
    assert codes() == ["PUBLISHED_AS_NOT_A_LISTED_RETIREMENT", "PUBLISHED_AS_NOT_THE_PUBLISHING_COMMIT"]

    # A1: a second card heading in one item body, naming an id the bus holds, is read too.
    commit(project, {sent: card("sent-card", " (edited after it was sent)", "a" * 40),
                     f"{cfg['outbox_dir']}/20261004-two.md": card("new-first", f"\n## {mod.PROJECT}/other\nrule: b")}, "two cards\n")
    assert codes() == ["CARD_ID_ALREADY_ON_BUS"]
    git(project, "rm", "-q", f"{cfg['outbox_dir']}/20261004-two.md")
    commit(project, {}, "drop two\n")

    # Sol r1 B1: a fourth, unrelated item whose claim IS the commit that added its id is still refused: only `retired` may claim.
    probe = f"{cfg['outbox_dir']}/20261216-review-probe.md"
    commit(project, {probe: card("other", " (a different rule)", "c" * 40)}, "probe\n")
    assert codes() == ["PUBLISHED_AS_NOT_A_LISTED_RETIREMENT"]
    git(project, "rm", "-q", probe)
    commit(project, {}, "drop probe\n")

    # Sol r1 B4: a listed item carrying two headings is checked heading by heading; the second card's own first addition is not
    # the claim, and a card with no known first addition (a clone that found no adding commit) is refused, never skipped.
    on_bus[f"{mod.PROJECT}/second"] = {"keys": ["1" * 16], "first_in": "e" * 40}
    commit(project, {sent: card("sent-card", f" (edited after it was sent)\n## {mod.PROJECT}/second\nrule: b", "a" * 40)}, "two\n")
    retired[sent] = ("a" * 40, (f"{mod.PROJECT}/sent-card", f"{mod.PROJECT}/second"))
    assert codes() == ["PUBLISHED_AS_NOT_THE_PUBLISHING_COMMIT"]
    on_bus[f"{mod.PROJECT}/second"]["first_in"] = None
    on_bus[f"{mod.PROJECT}/sent-card"]["first_in"] = None
    assert codes() == ["PUBLISHED_AS_FIRST_ADDITION_UNKNOWN", "PUBLISHED_AS_FIRST_ADDITION_UNKNOWN"]


def test_offline_a_card_whose_key_changed_after_the_snapshot_is_freshness_unknown(tmp_path):
    """Sol r1 B2: offline, the fixture cannot see a card the bus acquired after its snapshot. A tracked card with no
    published_as whose id the fixture lacks is clean while its key has held since the snapshot (any later publication carried
    that key, so the drain skips it), and CARD_FRESHNESS_UNKNOWN once its body changed after the snapshot. A fixture refreshed
    after the edit, or a clone (snapshot_ct None), clears it."""
    cfg = json.loads((REPO_ROOT / "doctrine-outbox.config.json").read_text(encoding="utf-8"))
    project = tmp_path / "project"
    subprocess.run(["git", "init", "-q", "-b", "master", str(project)], check=True, capture_output=True, text=True)
    commit(project, {cfg["tool_rel"]: "# the tool\n", "doctrine-outbox.config.json": json.dumps(cfg),
                     f"{cfg['outbox_dir']}/README.md": "# outbox\n"}, "init\n")
    mod = load_tool(project / "doctrine-outbox.config.json")
    path = f"{cfg['outbox_dir']}/20261216-new-first.md"
    # every version is a card the bus validator accepts, so each one could have been published (258f9418 A3)
    head = (f"---\ntarget: {mod.CARDS_TARGET}\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n---\n## {mod.PROJECT}/new-first\n"
            + R6_CARD_FIELDS)
    commit(project, {path: head + "rule: a rule.\n"}, "file it\n")
    added = int(git(project, "show", "-s", "--format=%ct", "HEAD"))
    on_bus = {f"{mod.PROJECT}/other": {"keys": ["0" * 16], "first_in": "c" * 40}}

    def codes(snapshot_ct: int | None) -> list[str]:
        return [p.split(" ")[0] for p in tracked_card_id_problems(mod, project, "HEAD", on_bus, {"0" * 16}, retired={},
                                                                  snapshot_ct=snapshot_ct)]

    old_snapshot = added - 30 * 86400
    assert codes(old_snapshot) == []
    commit(project, {path: head + "rule: a different body.\n"}, "edit it\n")
    assert codes(old_snapshot) == ["CARD_FRESHNESS_UNKNOWN"]
    assert codes(added + 30 * 86400) == []
    assert codes(None) == []
    # an id the fixture DOES hold is the duplicate itself, named once and not as freshness
    on_bus[f"{mod.PROJECT}/new-first"] = {"keys": ["2" * 16], "first_in": "d" * 40}
    assert codes(old_snapshot) == ["CARD_ID_ALREADY_ON_BUS"]
    del on_bus[f"{mod.PROJECT}/new-first"]

    # A2 (adversary c101e679): an edit committed on a topic branch BEFORE the snapshot and merged AFTER it reached the drain's
    # line after the snapshot; the first-parent history sees it at the merge.
    snapshot = added + 1000
    git(project, "checkout", "-q", "-b", "topic")
    commit(project, {path: head + "rule: edited on a topic.\n"}, "topic edit\n", env=dated(-(snapshot - 500 - time.time())))
    git(project, "checkout", "-q", "master")
    commit(project, {f"{cfg['outbox_dir']}/README.md": "# outbox, unrelated\n"}, "unrelated\n", env=dated(-(snapshot + 10 * 86400 - time.time())))
    git(project, "merge", "-q", "--no-ff", "-m", "merge topic", "topic", env=dated(-(snapshot + 10 * 86400 + 5 - time.time())))
    assert codes(snapshot + 2 * 86400) == ["CARD_FRESHNESS_UNKNOWN"]
    # and the same card re-filed at a new path after the snapshot (the old path's key was the one on the drain's line)
    moved = f"{cfg['outbox_dir']}/20261217-new-first-again.md"
    git(project, "rm", "-q", path)
    commit(project, {moved: head + "rule: edited on a topic.\n"}, "re-file\n", env=dated(-(snapshot + 11 * 86400 - time.time())))
    assert codes(snapshot + 2 * 86400) == ["CARD_FRESHNESS_UNKNOWN"]
    assert codes(snapshot + 20 * 86400) == []


def test_published_as_on_any_target_and_any_path_is_a_listed_retirement_or_refused(tmp_path):
    """Adversary c101e679 A4: a nested item on TRAPS.md claiming a bus commit is refused like a card claim; A10: the guard reads
    one commit, never a moving ref (every load is of the resolved sha)."""
    cfg = json.loads((REPO_ROOT / "doctrine-outbox.config.json").read_text(encoding="utf-8"))
    project = tmp_path / "project"
    subprocess.run(["git", "init", "-q", "-b", "master", str(project)], check=True, capture_output=True, text=True)
    commit(project, {cfg["tool_rel"]: "# the tool\n", "doctrine-outbox.config.json": json.dumps(cfg),
                     f"{cfg['outbox_dir']}/README.md": "# outbox\n"}, "init\n")
    mod = load_tool(project / "doctrine-outbox.config.json")
    nested = f"{cfg['outbox_dir']}/nested/20261216-sol-claim.md"
    commit(project, {nested: "---\ntarget: TRAPS.md\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n"
                             "published_as: fdbdef3608dd84c23e73f0abf729a13c926538bd\n---\n"
                             "### A successful merge can outrun its own VERIFIED evidence\nA different body.\n"}, "claim\n")
    reads: list[str] = []
    real = mod.load_outbox_items
    mod.load_outbox_items = lambda repo, ref: reads.append(ref) or real(repo, ref)
    problems = tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired=RETIRED_CARDS, snapshot_ct=None)
    assert [p.split(" ")[0] for p in problems] == ["PUBLISHED_AS_NOT_A_LISTED_RETIREMENT"] and nested in problems[0]
    assert reads == [git(project, "rev-parse", "HEAD")]


def test_a_card_hand_published_after_the_snapshot_is_the_clone_route_s_and_the_offline_limit_is_pinned(tmp_path):
    """Adversary c101e679 A1 (DISTINGUISH, pinned): a tracked card committed at 1797200000 and, after the fixture's snapshot
    (bus_committed_at), written onto the bus by hand with no `outbox:<key>` marker. The fixture predates that write, so offline
    the guard is clean: no data it holds says otherwise, and the same is true of a card committed AFTER the snapshot, so the
    commit time cannot be the dividing line. Failing closed on every card the fixture lacks would refuse every PR that files a
    card, since a card reaches the bus only after its own merge. The clone route reads the bus tip and names the duplicate
    (CARD_ID_ALREADY_ON_BUS) before any drain, and a drain-published copy (its key on the tip) stays clean."""
    cfg = json.loads((REPO_ROOT / "doctrine-outbox.config.json").read_text(encoding="utf-8"))
    project = tmp_path / "project"
    subprocess.run(["git", "init", "-q", "-b", "master", str(project)], check=True, capture_output=True, text=True)
    commit(project, {cfg["tool_rel"]: "# the tool\n", "doctrine-outbox.config.json": json.dumps(cfg),
                     f"{cfg['outbox_dir']}/README.md": "# outbox\n"}, "init\n", env=dated(time.time() - 1797100000))
    mod = load_tool(project / "doctrine-outbox.config.json")
    probe_id = f"{mod.PROJECT}/sol-freshness-probe"
    path = f"{cfg['outbox_dir']}/20261216-sol-freshness-probe.md"
    commit(project, {path: f"---\ntarget: {mod.CARDS_TARGET}\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n---\n"
                           + _r6_valid_cards(f"## {probe_id}\nrule: a rule.\n")}, "file it\n", env=dated(time.time() - 1797200000))
    [it] = [i for i in mod.load_outbox_items(project, "HEAD") if i["path"] == path]
    key, _block = mod.render_block(it["item"], it["source_commit"], mod.PROJECT)
    meta = load_bus_card_ids_fixture()
    assert probe_id not in meta["cards"] and meta["bus_committed_at"] > 1797200000

    def codes(on_bus: dict, bus_keys: set, snapshot_ct: int | None) -> list[str]:
        return [p.split(" ")[0] for p in tracked_card_id_problems(mod, project, "HEAD", on_bus, bus_keys, retired={},
                                                                  snapshot_ct=snapshot_ct)]

    offline = _bus_cards_on_record(mod, meta, "")
    assert codes(offline[0], offline[1], offline[3]) == []   # the stated offline limit: the snapshot cannot hold a later write
    fake_meta, bus = _fake_bus(meta)
    bus.tip_text = bus.pinned + f"\n## {probe_id}\nrule: a rule, written by hand.\n"
    bus.history += f"commit {'f' * 40}\n+## {probe_id}\n"
    on_bus, bus_keys, _tip, snapshot_ct = _bus_cards_on_record(mod, fake_meta, "clone", bus)
    assert on_bus[probe_id] == {"keys": [], "first_in": "f" * 40} and snapshot_ct is None
    assert codes(on_bus, bus_keys, snapshot_ct) == ["CARD_ID_ALREADY_ON_BUS"]
    # the same limit and the same answer for a drain of ANOTHER branch (sol r10 B5): its key is not this item's, and nothing
    # on this checkout's history says it ran
    bus.tip_text = bus.pinned + f"\n## {probe_id}\nrule: another branch's.\n- **Outbox:** outbox:1234567890abcdef mlv-app:0\n"
    on_bus, bus_keys, _tip, snapshot_ct = _bus_cards_on_record(mod, fake_meta, "clone", bus)
    assert key not in bus_keys and codes(on_bus, bus_keys, snapshot_ct) == ["CARD_ID_ALREADY_ON_BUS"]
    bus.tip_text = bus.pinned + f"\n## {probe_id}\nrule: a rule.\n- **Outbox:** outbox:{key} mlv-app:0\n"
    on_bus, bus_keys, _tip, snapshot_ct = _bus_cards_on_record(mod, fake_meta, "clone", bus)
    assert key in bus_keys and codes(on_bus, bus_keys, snapshot_ct) == []


# ---------- adversary pass 82669b17 (A1-A9): the literal inputs, RED on 82669b17 ----------

R4_SNAPSHOT = 1797409026


def _r4_project(tmp_path: Path, name: str):
    cfg = json.loads((REPO_ROOT / "doctrine-outbox.config.json").read_text(encoding="utf-8"))
    project = tmp_path / name
    subprocess.run(["git", "init", "-q", "-b", "master", str(project)], check=True, capture_output=True, text=True)
    commit(project, {cfg["tool_rel"]: "# the tool\n", "doctrine-outbox.config.json": json.dumps(cfg),
                     f"{cfg['outbox_dir']}/README.md": "# outbox\n"}, "init\n", env=dated(time.time() - (R4_SNAPSHOT - 400 * 86400)))
    return project, cfg, load_tool(project / "doctrine-outbox.config.json")


def _r4_card(mod, heading: str, rule: str, target: str = "") -> str:
    """A tracked item; on the cards target, a card the bus validator accepts (`rule` as its rule field, then the other four
    required fields), since a version the validator refuses was never published and is no freshness evidence (258f9418 A3)."""
    if (target or mod.CARDS_TARGET) == mod.CARDS_TARGET:
        rule = (rule if rule.startswith("rule:") else f"rule: {rule}") + "\n" + R6_CARD_FIELDS.rstrip("\n")
    return (f"---\ntarget: {target or mod.CARDS_TARGET}\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n---\n"
            f"{heading}\n{rule}\n")


# the four required card fields besides `rule` (validate-cards.mjs REQUIRED), each valid
R6_CARD_FIELDS = "mechanism: The fixture keeps an older version.\ncheck: Compare the published keys.\nsupersedes: none\nevidence: reported\n"


def _r6_valid_cards(body: str) -> str:
    """`body` with R6_CARD_FIELDS after each `## ` heading row, so every card in it is one the bus validator accepts (the guard
    reads a block the validator refuses on its own rows as one the drain never appends: b8f7e762 A1)."""
    return re.sub(r"(?m)^(## [^\n]*)$", lambda m: m.group(1) + "\n" + R6_CARD_FIELDS.rstrip("\n"), body)


def _r4_codes(mod, project: Path) -> list[str]:
    return [p.split(" ")[0] for p in tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired={}, snapshot_ct=R4_SNAPSHOT)]


def test_r4_freshness_reads_a_trimmed_heading_an_out_of_order_time_and_cards_items_only(tmp_path):
    """A1: an older version headed `##  id` (two spaces; the bus trims it to the id) is the same card. A2: a parent with the old
    key after the snapshot is read although its first-parent child is dated exactly at the cutoff. A3: a TRAPS.md item that only
    mentions the heading in its body is no version of the card."""
    project, cfg, mod = _r4_project(tmp_path, "a1")
    path = f"{cfg['outbox_dir']}/20261216-sol-freshness-probe.md"
    probe = f"## {mod.PROJECT}/sol-freshness-probe"
    commit(project, {path: _r4_card(mod, probe.replace("## ", "##  "), "Old rule.")}, "old\n", env=dated(time.time() - (R4_SNAPSHOT + 975)))
    commit(project, {path: _r4_card(mod, probe, "New rule.")}, "new\n", env=dated(time.time() - (R4_SNAPSHOT + 976)))
    assert _r4_codes(mod, project) == ["CARD_FRESHNESS_UNKNOWN"]

    project, cfg, mod = _r4_project(tmp_path, "a2")
    commit(project, {path: _r4_card(mod, probe, "Old rule.")}, "parent\n", env=dated(time.time() - (R4_SNAPSHOT + 975)))
    commit(project, {path: _r4_card(mod, probe, "New rule.")}, "child\n",
           env=dated(time.time() - (R4_SNAPSHOT - BUS_SNAPSHOT_SKEW_SEC)))
    assert _r4_codes(mod, project) == ["CARD_FRESHNESS_UNKNOWN"]

    project, cfg, mod = _r4_project(tmp_path, "a3")
    trap = f"{cfg['outbox_dir']}/20261216-historical-trap.md"
    commit(project, {trap: _r4_card(mod, "### Historical note", f"{probe}\nExample heading.", "TRAPS.md")}, "trap\n",
           env=dated(time.time() - (R4_SNAPSHOT + 975)))
    git(project, "rm", "-q", trap)
    commit(project, {path: _r4_card(mod, probe, "The first card of that id.")}, "card\n", env=dated(time.time() - (R4_SNAPSHOT + 976)))
    assert _r4_codes(mod, project) == []


def test_r4_an_unread_historical_version_and_a_working_tree_config_are_refused(tmp_path):
    """A4: a historical blob that does not read (a sharing violation) fails the guard, never reads as an unchanged key. A5: a
    tool configured from a working-tree config that differs from the committed one (outbox_dir pointed elsewhere) is refused."""
    project, cfg, mod = _r4_project(tmp_path, "a4")
    path = f"{cfg['outbox_dir']}/20261216-sol-freshness-probe.md"
    probe = f"## {mod.PROJECT}/sol-freshness-probe"
    old = commit(project, {path: _r4_card(mod, probe, "Old rule.")}, "old\n", env=dated(time.time() - (R4_SNAPSHOT + 975)))
    commit(project, {path: _r4_card(mod, probe, "New rule.")}, "new\n", env=dated(time.time() - (R4_SNAPSHOT + 976)))
    real = mod.git_show_item_text
    mod.git_show_item_text = lambda repo, spec: (128, "", "sharing violation", False) if spec.startswith(old) else real(repo, spec)
    with pytest.raises(mod.GitError, match="sharing violation"):   # the drain's loader raises; since r5 the scan reads through it
        _r4_codes(mod, project)
    mod.git_show_item_text = real

    shadow = json.loads((project / "doctrine-outbox.config.json").read_text(encoding="utf-8"))
    shadow["outbox_dir"] = "doctrine-outbox-shadow"
    (project / "doctrine-outbox.config.json").write_text(json.dumps(shadow), encoding="utf-8")
    shadowed = load_tool(project / "doctrine-outbox.config.json")
    with pytest.raises(AssertionError, match="doctrine-outbox.config.json committed at"):
        _r4_codes(shadowed, project)
    # adversary df8c3bdc A4: the shadow config loaded, then the committed file restored on disk before the guard reads it
    (project / "doctrine-outbox.config.json").write_text(json.dumps(cfg), encoding="utf-8")
    with pytest.raises(AssertionError, match="doctrine-outbox.config.json committed at"):
        _r4_codes(shadowed, project)
    assert _r4_codes(load_tool(project / "doctrine-outbox.config.json"), project) == ["CARD_FRESHNESS_UNKNOWN"]


def test_r4_any_number_of_pending_ids_is_read_within_the_command_line_limit(tmp_path, monkeypatch):
    """A8: 403 pending ids of 60 `a`s and a four-digit suffix: no git command the guard runs is longer than the Windows limit
    (32767), and the answer is a verdict, not WinError 206. Every command the tool starts is measured (since r5 the scan reads
    through the drain's loader, not git_try)."""
    project, cfg, mod = _r4_project(tmp_path, "a8")
    pending = {f"{mod.PROJECT}/{'a' * 60}{n:04d}": "0" * 16 for n in range(403)}
    head = git(project, "rev-parse", "HEAD")
    lengths = _record_command_lengths(mod, monkeypatch)
    assert _ids_rekeyed_since(mod, project, head, pending, 0) == {}
    assert lengths and max(lengths) < 16384   # half the Windows limit (32767): room for quoting and the git path


def test_r4_the_clone_reader_refuses_a_partial_clone_a_dead_origin_and_a_moved_outside_key():
    """A6: a partial (promisor) clone is refused before any object read, whatever git version runs. A7: an origin/master that is
    present but does not resolve fails, never falls back to an older local master. A9: keys_outside_cards naming a key the bus
    keeps inside a card is refused although the union of keys is unchanged."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    fake_meta, bus = _fake_bus(meta)
    bus.tip_text = bus.pinned
    bus.config = "core.bare=false\nextensions.partialclone=origin\nremote.origin.promisor=true\n"
    with pytest.raises(AssertionError, match="partial clone"):
        _bus_cards_on_record(mod, fake_meta, "clone", bus)

    fake_meta, bus = _fake_bus(meta)
    bus.tip_text = bus.pinned
    bus.refs = ["refs/heads/master", "refs/remotes/origin/master"]
    bus.unresolvable = {"refs/remotes/origin/master"}

    def dead_origin(clone: str, *args: str) -> str | None:
        if args[0] == "rev-parse":
            return None if "origin/master" in args[-1] else fake_meta["bus_sha"] + "\n"
        if args[0] == "merge-base":
            return ""
        if args[0] == "show" and args[1].endswith(f":{fake_meta['path']}") and args[1] != f"{bus.tip}:{fake_meta['path']}":
            return bus.pinned
        if args[0] == "log":
            return bus.history
        return bus(clone, *args)

    with pytest.raises(AssertionError, match="present but does not resolve"):
        _bus_cards_on_record(mod, fake_meta, "clone", dead_origin)

    gone_id, gone_key = "mlv-app/near-realtime-pr-ask-ack-and-self-reply-filter", "41a2088ed0793eeb"
    fake_meta, bus = _fake_bus({**meta, "keys_outside_cards": [gone_key]})
    bus.tip_text = bus.pinned
    assert gone_key in fake_meta["cards"][gone_id]["keys"]
    with pytest.raises(AssertionError, match="keys_outside_cards does not match"):
        _bus_cards_on_record(mod, fake_meta, "clone", bus)


def test_r5_outbox_versions_since_reads_every_carried_version_once_on_generated_lines():
    """The reader the freshness scan rests on since r5 (it replaces the grep batching of 82669b17 A8, so no id is on a command
    line), over 500 generated first-parent lines: commit times on both sides of the cutoff and random outbox-touching commits.
    Oracle, a forward scan: a commit's version is the first touching commit at or after it toward the root; the window is every
    commit from the tip down to the OLDEST one dated after the cutoff, whatever the dates between (a commit that reached the
    line after one dated past the cutoff may have been drained after it: adversary 8214b669 A1), plus the commit just below it
    (the tip alone when none is dated after the cutoff); the answer is those versions, newest first, once each. A line with no
    touching commit is an unread history (assert), never an empty answer."""
    import random
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    rng = random.Random(20261216)
    since = 1000
    for case in range(500):
        line = [(f"{case:08x}{i:032x}", rng.choice([since - 2, since - 1, since, since + 1, since + 2])) for i in range(rng.randint(1, 12))]
        touching = [c for c, _ct in line if rng.random() < 0.4]
        mod.git = lambda _repo, *args, line=line, touching=touching, **_kw: (
            "\n".join(touching) if "--" in args else "\n".join(f"{c} {ct}" for c, ct in line))
        oldest_new = max((i for i, (_c, ct) in enumerate(line) if ct > since), default=-1)
        window = range(min(oldest_new + 2, len(line)))
        want: list[str] = []
        for i in window:
            version = next((c for c, _ct in line[i:] if c in touching), None)
            if version is not None and version not in want:
                want.append(version)
        if not touching:
            with pytest.raises(AssertionError, match="unread history"):
                _outbox_versions_since(mod, Path("."), line[0][0], since)
            continue
        got = _outbox_versions_since(mod, Path("."), line[0][0], since)
        assert got == want
        assert len(got) == len(set(got)) and set(got) <= set(touching)


# ---------- adversary pass df8c3bdc (A1-A3, A5-A12, A14): the literal inputs, RED on e5a45d10 ----------

R5_CUTOFF = R4_SNAPSHOT - BUS_SNAPSHOT_SKEW_SEC
VALIDATE_CARDS_MJS = Path(__file__).resolve().parent / "fixtures" / "bus-validate-cards" / "validate-cards.mjs"
FLEET_MEMBERSHIP_MJS = VALIDATE_CARDS_MJS.with_name("fleet-membership.mjs")   # the one file validate-cards.mjs imports
FLEET_MEMBERSHIP_REL = "tools/fleet-membership.mjs"


def _at(ct: int) -> dict[str, str]:
    """A commit dated exactly at `ct` (dated() drifts by the time the call takes)."""
    return {"GIT_AUTHOR_DATE": f"{ct} +0000", "GIT_COMMITTER_DATE": f"{ct} +0000"}


def _record_command_lengths(mod, monkeypatch) -> list[int]:
    """The character count of every command line the tool module starts, through a subprocess shim on that module only."""
    import types
    lengths: list[int] = []
    real = subprocess.run

    def run(argv, *args, **kwargs):
        lengths.append(len(subprocess.list2cmdline([str(a) for a in argv])))
        return real(argv, *args, **kwargs)

    monkeypatch.setattr(mod, "subprocess", types.SimpleNamespace(**{**vars(subprocess), "run": run}))
    return lengths


def test_r5_a1_a_historical_blob_that_does_not_read_fails_the_guard(tmp_path):
    """df8c3bdc A1: after the snapshot a card is filed with `rule: old` and edited to `rule: new` at HEAD; the old version's blob is
    gone from the object store while its commit and tree still read. The guard raises; a blob git cannot read is never a miss."""
    project, cfg, mod = _r4_project(tmp_path, "r5a1")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    probe = f"## {mod.PROJECT}/sol-probe"
    old = commit(project, {path: _r4_card(mod, probe, "rule: old.")}, "old\n", env=_at(R4_SNAPSHOT + 975))
    commit(project, {path: _r4_card(mod, probe, "rule: new.")}, "new\n", env=_at(R4_SNAPSHOT + 976))
    blob = git(project, "rev-parse", f"{old}:{path}")
    loose = project / ".git" / "objects" / blob[:2] / blob[2:]
    os.chmod(loose, 0o644)
    loose.unlink()
    with pytest.raises(mod.GitError):
        _r4_codes(mod, project)


def test_r5_a2_a_first_parent_commit_that_left_the_outbox_alone_still_carries_the_old_version(tmp_path):
    """df8c3bdc A2: A (cutoff - 1) files the card with `rule: old`; B (snapshot + 1) changes only docs/note.md and so still carries
    A's version, which the drain could publish after the snapshot; C, B's child and HEAD, is dated exactly at the cutoff and
    changes the card to `rule: new`."""
    project, cfg, mod = _r4_project(tmp_path, "r5a2")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    probe = f"## {mod.PROJECT}/sol-probe"
    commit(project, {path: _r4_card(mod, probe, "rule: old.")}, "A\n", env=_at(R5_CUTOFF - 1))
    commit(project, {"docs/note.md": "a note\n"}, "B\n", env=_at(R4_SNAPSHOT + 1))
    commit(project, {path: _r4_card(mod, probe, "rule: new.")}, "C\n", env=_at(R5_CUTOFF))
    assert _r4_codes(mod, project) == ["CARD_FRESHNESS_UNKNOWN"]


def test_r5_a3_only_a_version_the_drain_would_publish_to_cards_is_a_version_of_the_card(tmp_path):
    """df8c3bdc A3: an older cards item with the same id under kernel-filing/, as the outbox README.md, under a name the drain
    refuses, or carrying a `published_as` retirement, was never appended by the drain; the id's first filing at the drain's
    own path afterwards is clean."""
    for name, rel, extra in (("kernel", "kernel-filing/20261216-sol-probe.md", ""), ("readme", "README.md", ""),
                             ("badname", "Sol_Probe.md", ""), ("claim", "20261215-sol-probe-claim.md", f"published_as: {'a' * 40}\n")):
        project, cfg, mod = _r4_project(tmp_path, f"r5a3-{name}")
        probe = f"## {mod.PROJECT}/sol-probe"
        old_path = f"{cfg['outbox_dir']}/{rel}"
        commit(project, {old_path: f"---\ntarget: {mod.CARDS_TARGET}\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n{extra}---\n"
                                   f"{probe}\nrule: old.\n"}, "old\n", env=_at(R4_SNAPSHOT + 3))
        git(project, "rm", "-q", old_path)
        commit(project, {f"{cfg['outbox_dir']}/20261216-sol-probe.md": _r4_card(mod, probe, "rule: new.")}, "file\n",
               env=_at(R4_SNAPSHOT + 4))
        assert (name, _r4_codes(mod, project)) == (name, [])


def test_r5_a7_a_non_ascii_item_path_is_read_back(tmp_path, monkeypatch):
    """df8c3bdc A7: with core.quotePath=true (git's default), a fresh unchanged card at doctrine-outbox/café/... is read, not
    refused because a quoted path was asked for literally."""
    project, cfg, mod = _r4_project(tmp_path, "r5a7")
    commit(project, {f"{cfg['outbox_dir']}/café/20261216-sol-probe.md": _r4_card(mod, f"## {mod.PROJECT}/sol-probe", "rule: fresh.")},
           "fresh\n", env=_at(R4_SNAPSHOT + 975))
    for k, v in {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "core.quotePath", "GIT_CONFIG_VALUE_0": "true"}.items():
        monkeypatch.setenv(k, v)
    assert _r4_codes(mod, project) == []


def test_r5_a9_an_over_long_second_heading_gets_a_verdict_within_the_command_line_limit(tmp_path, monkeypatch):
    """df8c3bdc A9: a cards item whose second heading is `## mlv-app/` and 33,000 `a`s; no id is in the snapshot. No command the
    guard starts is longer than half the Windows limit (32767), and the answer is a verdict, not WinError 206."""
    project, cfg, mod = _r4_project(tmp_path, "r5a9")
    commit(project, {f"{cfg['outbox_dir']}/20261216-sol-probe.md":
                     _r4_card(mod, f"## {mod.PROJECT}/sol-probe", f"rule: a.\n## {mod.PROJECT}/{'a' * 33000}")}, "long\n",
           env=_at(R4_SNAPSHOT + 975))
    lengths = _record_command_lengths(mod, monkeypatch)
    assert _r4_codes(mod, project) == []
    assert lengths and max(lengths) < 16384


def test_r5_a5_a_promisor_remote_is_refused_in_every_spelling_git_reads_as_true():
    """df8c3bdc A5: remote.origin.promisor = yes, on, 1, TRUE, 2 or with no value is a partial clone; false, no, off, 0 and an
    empty value are not."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    for row in ("remote.origin.promisor=yes", "remote.origin.promisor=on", "remote.origin.promisor=1", "remote.origin.promisor",
                "remote.origin.promisor=TRUE", "remote.origin.promisor=2", "remote.fork.partialclonefilter=blob:none"):
        fake_meta, bus = _fake_bus(meta)
        bus.tip_text = bus.pinned
        bus.config = f"core.bare=false\n{row}\n"
        with pytest.raises(AssertionError, match="partial clone"):
            _bus_cards_on_record(mod, fake_meta, "clone", bus)
    for row in ("remote.origin.promisor=false", "remote.origin.promisor=no", "remote.origin.promisor=off",
                "remote.origin.promisor=0", "remote.origin.promisor="):
        fake_meta, bus = _fake_bus(meta)
        bus.tip_text = bus.pinned
        bus.config = f"core.bare=false\n{row}\n"
        assert _bus_cards_on_record(mod, fake_meta, "clone", bus)[2] == bus.tip


def test_r5_a6_a_dangling_or_absent_origin_master_refuses_the_clone_route(tmp_path):
    """df8c3bdc A6: a real clone whose refs/remotes/origin/master is a symbolic ref to an absent ref (for-each-ref drops it) and
    whose local master reads; and a clone with an origin remote but no origin/master. Neither falls back to master."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    real = tmp_path / "bus"
    subprocess.run(["git", "init", "-q", "-b", "master", str(real)], check=True, capture_output=True, text=True)
    commit(real, {"README.md": "bus\n"}, "init\n")
    for origin_url, symref in (("", True), ("remote.origin.url=https://example.invalid/bus.git\n", False)):
        if symref:
            git(real, "symbolic-ref", "refs/remotes/origin/master", "refs/remotes/origin/gone")
        else:
            git(real, "update-ref", "-d", "--no-deref", "refs/remotes/origin/master")
        fake_meta, bus = _fake_bus(meta)
        bus.tip_text = bus.pinned
        bus.config = "core.bare=false\n" + origin_url

        def run_git(clone: str, *args: str, bus=bus) -> str | None:
            return _bus_git(str(real), *args) if args[0] in ("for-each-ref", "symbolic-ref", "rev-parse", "show-ref") else bus(clone, *args)

        with pytest.raises(AssertionError, match="origin/master is present but does not resolve"):
            _bus_cards_on_record(mod, fake_meta, "clone", run_git)


def test_r5_a10_a_replace_ref_cannot_swap_the_tree_either_route_reads(tmp_path):
    """df8c3bdc A10: H adds a card whose id the bus holds under another key; refs/replace/H points at its parent P. The guard
    reads H's tree and names the duplicate; a bus read of H's file reads H's bytes."""
    project, cfg, mod = _r4_project(tmp_path, "r5a10")
    parent = git(project, "rev-parse", "HEAD")
    head = commit(project, {f"{cfg['outbox_dir']}/20261216-replace-probe.md": _r4_card(mod, f"## {EX3}", "rule: a new body.")}, "H\n")
    git(project, "replace", head, parent)
    problems = tracked_card_id_problems(mod, project, "HEAD", {EX3: {"keys": ["0" * 16], "first_in": "b" * 40}}, {"0" * 16},
                                        retired={}, snapshot_ct=None)
    assert [p.split(" ")[0] for p in problems] == ["CARD_ID_ALREADY_ON_BUS"]
    assert _bus_git(str(project), "show", f"{head}:{cfg['outbox_dir']}/20261216-replace-probe.md") is not None


def test_r5_a11_a_global_trace2_target_gets_no_trace_from_either_route(tmp_path, monkeypatch):
    """df8c3bdc A11: a global git config naming trace2 normal, event and perf targets, and no GIT_TRACE* variable. A bus read and
    the guard's project reads write no trace file; the control (plain git with that config) does, so the config is live."""
    project, cfg, mod = _r4_project(tmp_path, "r5a11")
    home = tmp_path / "home"
    home.mkdir()
    traces = {n: tmp_path / f"trace-{n}.txt" for n in ("normal", "event", "perf")}
    (home / ".gitconfig").write_text("[trace2]\n" + "".join(f"\t{n}Target = {p.as_posix()}\n" for n, p in traces.items()),
                                     encoding="utf-8")
    for name in [k for k in os.environ if k.upper().startswith("GIT_") or k.upper() == "XDG_CONFIG_HOME"]:
        monkeypatch.delenv(name)
    monkeypatch.setenv("HOME", str(home))
    monkeypatch.setenv("USERPROFILE", str(home))
    subprocess.run(["git", "-C", str(project), "rev-parse", "--git-dir"], check=True, capture_output=True)
    assert all(p.exists() for p in traces.values()), "control: the global trace2 config is not read on this host"
    for p in traces.values():
        p.unlink()
    assert (_bus_git(str(project), "rev-parse", "--git-dir") or "").strip() == ".git"
    tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired={}, snapshot_ct=None)
    assert [n for n, p in traces.items() if p.exists()] == []


def test_r5_a12_a_binary_diff_attribute_does_not_hide_a_heading_addition(tmp_path):
    """df8c3bdc A12: the bus clone's info/attributes marks the cards file `-diff`; its history still shows the commit that added
    each heading, so first_in is re-derived, never falsely refused."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    real = tmp_path / "bus"
    subprocess.run(["git", "init", "-q", "-b", "master", str(real)], check=True, capture_output=True, text=True)
    added = commit(real, {meta["path"]: "## mlv-app/text-probe\nrule: a.\n"}, "add\n")
    (real / ".git" / "info").mkdir(exist_ok=True)
    (real / ".git" / "info" / "attributes").write_text(f"{meta['path']} -diff\n", encoding="utf-8")
    fake_meta, bus = _fake_bus({**meta, "keys_outside_cards": [], "cards": {"mlv-app/text-probe": {"keys": [], "first_in": added}}})
    bus.tip_text = bus.pinned

    def run_git(clone: str, *args: str) -> str | None:
        return _bus_git(str(real), *[added if a == bus.tip else a for a in args]) if args[0] == "log" else bus(clone, *args)

    assert _bus_cards_on_record(mod, fake_meta, "clone", run_git)[0]["mlv-app/text-probe"]["first_in"] == added


def test_r5_a14_manifest_fields_match_their_declared_widths_exactly():
    """df8c3bdc A14: a bus_sha, sha256_lf, first_in or key with a trailing LF is refused (fullmatch, not `$`)."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    ex3 = meta["cards"][EX3]
    for bad in ({"bus_sha": meta["bus_sha"] + "\n"}, {"sha256_lf": meta["sha256_lf"] + "\n"},
                {"keys_outside_cards": ["0123456789abcdef\n"]},
                {"cards": {**meta["cards"], EX3: {**ex3, "first_in": ex3["first_in"] + "\n"}}},
                {"cards": {**meta["cards"], EX3: {**ex3, "keys": [k + "\n" for k in ex3["keys"]] or ["0123456789abcdef\n"]}}}):
        with pytest.raises(AssertionError):
            _bus_cards_on_record(mod, {**meta, **bad}, "")


def test_r5_a8_a_no_card_row_closes_the_card_as_the_bus_validator_does():
    """df8c3bdc A8: after the last card's fields, `no-card: T1 historical outbox:0123456789abcdef`. The validator closes the card
    at that row, so the key is outside every card."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    text = "## mlv-app/x\nrule: a.\nno-card: T1 historical outbox:0123456789abcdef\n"
    assert bus_card_keys(text, mod._JS_WS_CHARS) == ({"mlv-app/x": []}, {"0123456789abcdef"})
    assert bus_keys_outside_cards(text) == {"0123456789abcdef"}


@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
def test_r5_a8_card_key_attribution_matches_the_bus_validator_on_generated_files():
    """df8c3bdc A8, differential: 400 generated cards files (headings, fields, bold notes, `no-card:` rows, blank rows, a `# `
    title, free text; keys anywhere) against the vendored validate-cards.mjs's own card extents (parseCardsFile line..endLine).
    Each card's keys and the keys outside every card are exactly the oracle's."""
    import random
    ws = load_tool(REPO_ROOT / "doctrine-outbox.config.json")._JS_WS_CHARS
    rng = random.Random(20261216)
    texts: list[str] = []
    for _ in range(400):
        rows: list[str] = []
        for n in range(rng.randint(0, 14)):
            key = "".join(rng.choice("0123456789abcdef") for _ in range(16))
            rows.append(rng.choice([
                f"## mlv-app/c{n}", f"##  mlv-app/c{n}", f"## mlv-app/c{n} outbox:{key}", f"rule: r outbox:{key}",
                f"- **Outbox:** outbox:{key} mlv-app:0", f"no-card: T{n + 1} reason outbox:{key}", f"no-card:x outbox:{key}",
                "", "   ", f"# Title outbox:{key}", f"free text outbox:{key}", f"  continued outbox:{key}", "rule: plain"]))
        texts.append("\n".join(rows) + rng.choice(["", "\n", "\r\n"]))
    script = (f"import {{ readFileSync }} from 'node:fs'; import {{ parseCardsFile }} from '{VALIDATE_CARDS_MJS.as_uri()}';\n"
              "const texts = JSON.parse(readFileSync(0, 'utf8'));\n"
              "process.stdout.write(JSON.stringify(texts.map((t) => parseCardsFile(t, 'mlv-app', ['mlv-app']).cards"
              ".map((c) => [c.id, c.line, c.endLine]))));\n")
    # NODE_OPTIONS and NODE_PATH stripped, as the drain runs the validator (adversary b8f7e762 A8)
    result = subprocess.run([shutil.which("node"), "--input-type=module", "-e", script], input=json.dumps(texts),
                            capture_output=True, text=True, encoding="utf-8", timeout=180,
                            env={k: v for k, v in os.environ.items() if k.upper() not in ("NODE_OPTIONS", "NODE_PATH")})
    assert result.returncode == 0, result.stderr
    for text, extents in zip(texts, json.loads(result.stdout)):
        rows = text.replace("\r\n", "\n").split("\n")
        covered: set[int] = set()
        want: dict[str, list[str]] = {}
        for card_id, line, end in extents:
            want.setdefault(card_id, [])
            for i in range(line - 1, end):
                covered.add(i)
                want[card_id] += [k for k in _BUS_KEY_RE.findall(rows[i]) if k not in want[card_id]]
        outside = {k for i, row in enumerate(rows) if i not in covered for k in _BUS_KEY_RE.findall(row)}
        cards, keys = bus_card_keys(text, ws)
        assert (text, cards, bus_keys_outside_cards(text)) == (text, want, outside)
        assert keys == set(_BUS_KEY_RE.findall(text))


def test_r5_a5_the_promisor_flag_reads_true_wherever_git_does_on_generated_values(tmp_path):
    """df8c3bdc A5, differential against git itself: each generated remote.origin.promisor value is written with git config, read
    back through `git config --list` as the clone reader reads it, and compared with git's own typed read (`--type=bool`).
    Wherever git reads true, or refuses the value, the reader reads true (a promisor is never missed); git's false spellings
    read false; a key with no value reads true."""
    import random
    repo = tmp_path / "cfg"
    subprocess.run(["git", "init", "-q", str(repo)], check=True, capture_output=True, text=True)
    rng = random.Random(20261216)
    values = ["true", "false", "yes", "no", "on", "off", "1", "0", "2", "-1", "+0", "00", "0x0", "0x1", "0X10", "08", "1k", "0k",
              "0g", "maybe", "", " 0", "0 ", "tRuE", "Off", "0x", "+", "-0", "007", "1m"]
    values += ["".join(rng.choice("01xk+- a9") for _ in range(rng.randint(1, 4))) for _ in range(25)]

    def listed(name: str) -> str | None:
        [row] = [r for r in (_bus_git(str(repo), "config", "--local", "--list") or "").lower().split("\n") if r.partition("=")[0] == name]
        key, sep, value = row.partition("=")
        return value if sep else None

    values += ["\t0", "\v0", " -0x0", " +0k", "+ 0", "0x0g", "1.0", " false", "false "]
    for value in values:
        git(repo, "config", "--", "remote.origin.promisor", value)   # `--`: a value may start with `-`
        typed = subprocess.run(["git", "-C", str(repo), "config", "--type=bool", "remote.origin.promisor"], capture_output=True, text=True)
        # exact both ways (adversary 0ef79dc9 A7): git's false forms, a leading-whitespace zero included, never refuse a full clone
        assert _git_bool_true_or_unknown(listed("remote.origin.promisor")) == (typed.returncode != 0 or typed.stdout.strip() == "true"), (
            value, typed.stdout, typed.stderr)
    for value in ("false", "no", "off", "", "0", "0x0", "-0", "000", "0k"):
        git(repo, "config", "--", "remote.origin.promisor", value)
        assert not _git_bool_true_or_unknown(listed("remote.origin.promisor")), value
    with (repo / ".git" / "config").open("a", encoding="utf-8") as cfg:
        cfg.write('[remote "bare"]\n\tpromisor\n')
    assert git(repo, "config", "--type=bool", "remote.bare.promisor") == "true" and _git_bool_true_or_unknown(listed("remote.bare.promisor"))


# ---------- adversary pass 0ef79dc9 (A1, A3-A9): the literal inputs, RED on 0ef79dc9; A2 is the pinned offline limit ----------

def _r5b_card(mod, rule: str) -> str:
    return (f"---\ntarget: {mod.CARDS_TARGET}\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n---\n"
            f"## {mod.PROJECT}/sol-freshness-probe\nrule: {rule}\nmechanism: The fixture retains its previous version.\n"
            "check: Compare the two published keys.\nsupersedes: None.\nevidence: reported\n")


def test_r5b_a1_each_version_is_read_under_the_config_committed_with_it(tmp_path):
    """0ef79dc9 A1: the card is filed under doctrine-outbox/archive/ while the config sets no sent_dir (the drain publishes it),
    then sent_dir becomes `archive` and the same id is filed at the top level with a new rule. The old version is a version of
    the card under ITS config, so the guard says CARD_FRESHNESS_UNKNOWN."""
    project, cfg, mod = _r4_project(tmp_path, "r5b1")
    commit(project, {f"{cfg['outbox_dir']}/archive/20261216-sol-probe.md": _r5b_card(mod, "Old rule.")}, "old\n", env=_at(R4_SNAPSHOT + 1))
    commit(project, {"doctrine-outbox.config.json": json.dumps({**cfg, "sent_dir": "archive"}),
                     f"{cfg['outbox_dir']}/20261216-sol-probe.md": _r5b_card(mod, "New rule.")}, "sent_dir\n", env=_at(R4_SNAPSHOT + 2))
    assert _r4_codes(load_tool(project / "doctrine-outbox.config.json"), project) == ["CARD_FRESHNESS_UNKNOWN"]


def test_r5b_a3_a_version_the_drain_refuses_before_publishing_is_no_version_of_the_card(tmp_path):
    """0ef79dc9 A3: the older version's rule names an email address, so the drain's Law-4 screen refuses it before it can be a
    candidate; the corrected card is clean."""
    project, cfg, mod = _r4_project(tmp_path, "r5b3")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    commit(project, {path: _r5b_card(mod, "Contact nobody@example.invalid.")}, "old\n", env=_at(R4_SNAPSHOT + 1))
    commit(project, {path: _r5b_card(mod, "New rule.")}, "new\n", env=_at(R4_SNAPSHOT + 2))
    assert _r4_codes(mod, project) == []


def test_r5b_a4_a_shallow_project_is_refused_on_the_clone_route_too(tmp_path):
    """0ef79dc9 A4: a depth-one checkout of H (A added the PENDING card, H is an unrelated child) reads H as the card's source
    commit, so its key is not the drain's. The clone route (snapshot_ct None) refuses the shallow checkout instead of naming an
    unchanged published card."""
    project, cfg, mod = _r4_project(tmp_path, "r5b4")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    commit(project, {path: _r5b_card(mod, "A rule.")}, "A\n")
    [it] = [i for i in mod.load_outbox_items(project, "HEAD") if i["path"] == path]
    key, _block = mod.render_block(it["item"], it["source_commit"], mod.PROJECT)
    commit(project, {"docs/note.md": "x\n"}, "H\n")
    shallow = tmp_path / "shallow"
    subprocess.run(["git", "clone", "-q", "--depth", "1", project.as_uri(), str(shallow)], check=True, capture_output=True, text=True)
    smod = load_tool(shallow / "doctrine-outbox.config.json")
    with pytest.raises(AssertionError, match="shallow"):
        tracked_card_id_problems(smod, shallow, "HEAD", {f"{mod.PROJECT}/sol-freshness-probe": {"keys": [key], "first_in": "a" * 40}},
                                 {key}, retired={}, snapshot_ct=None)


def test_r5b_a5_the_committed_config_is_loaded_by_the_tools_loader_and_compared_whole(tmp_path):
    """0ef79dc9 A5: (1) the judged commit's config says schema `wrong` while the working file is valid: the tool's loader refuses
    it. (2) the module was loaded with one more law4_extra row and the working file restored: its Law-4 screen is not the
    committed one, so the guard refuses."""
    project, cfg, mod = _r4_project(tmp_path, "r5b5")
    cfg_path = project / "doctrine-outbox.config.json"
    commit(project, {"doctrine-outbox.config.json": json.dumps({**cfg, "schema": "wrong"})}, "bad schema\n")
    cfg_path.write_text(json.dumps(cfg), encoding="utf-8")
    live = load_tool(cfg_path)
    with pytest.raises(live.Refusal, match="schema"):
        _r4_codes(live, project)
    commit(project, {"doctrine-outbox.config.json": json.dumps(cfg)}, "good schema\n")
    cfg_path.write_text(json.dumps({**cfg, "law4_extra": cfg["law4_extra"] + [{"name": "probe rule", "pattern": "New rule"}]}),
                        encoding="utf-8")
    probed = load_tool(cfg_path)
    cfg_path.write_text(json.dumps(cfg), encoding="utf-8")
    with pytest.raises(AssertionError, match="committed at"):
        _r4_codes(probed, project)


def _real_bus_with(tmp_path: Path, *config: tuple[str, str]) -> Path:
    real = tmp_path / "bus"
    subprocess.run(["git", "init", "-q", "-b", "master", str(real)], check=True, capture_output=True, text=True)
    commit(real, {"README.md": "bus\n"}, "init\n")
    for key, value in config:
        git(real, "config", "--", key, value)
    return real


def test_r5b_a6_a_config_value_holding_a_line_feed_is_one_record(tmp_path):
    """0ef79dc9 A6: review.note holds `two lines` LF `remote.unused.promisor=true`; there is no such key, so a full clone is not
    refused as partial (the config is read NUL-framed)."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    real = _real_bus_with(tmp_path, ("review.note", "two lines\nremote.unused.promisor=true"))
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text = bus.pinned

    def run_git(clone: str, *args: str) -> str | None:
        return _bus_git(str(real), *args) if args[0] == "config" else bus(clone, *args)

    assert _bus_cards_on_record(mod, fake_meta, "clone", run_git)[2] == bus.tip


def test_r5b_a7_a_leading_whitespace_zero_promisor_is_false(tmp_path):
    """0ef79dc9 A7: remote.unused.promisor = " 0" or TAB 0 reads false in git, so the full clone is read."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    for n, value in enumerate((" 0", "\t0")):
        real = _real_bus_with(tmp_path / f"v{n}", ("remote.unused.promisor", value))
        fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
        bus.tip_text = bus.pinned

        def run_git(clone: str, *args: str, bus=bus, real=real) -> str | None:
            return _bus_git(str(real), *args) if args[0] == "config" else bus(clone, *args)

        assert _bus_cards_on_record(mod, fake_meta, "clone", run_git)[2] == bus.tip


def test_r5b_a8_a_fetch_only_origin_remote_still_requires_origin_master(tmp_path):
    """0ef79dc9 A8: the origin section holds only a fetch refspec (no url) and refs/remotes/origin/master is absent; local master
    reads. The reader refuses instead of answering from master."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    real = _real_bus_with(tmp_path, ("remote.origin.fetch", "+refs/heads/master:refs/remotes/origin/master"))
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text = bus.pinned

    def run_git(clone: str, *args: str) -> str | None:
        return _bus_git(str(real), *args) if args[0] in ("config", "for-each-ref", "symbolic-ref", "rev-parse", "show-ref") else bus(clone, *args)

    with pytest.raises(AssertionError, match="origin/master is present but does not resolve"):
        _bus_cards_on_record(mod, fake_meta, "clone", run_git)


def test_r5b_a9_a_manifest_card_id_must_be_a_canonical_card_id():
    """0ef79dc9 A9 (advisory): a manifest card keyed ' ', '' or 'mlv-app/sol-probe ' is refused."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    for bad_id in (" ", "", f"{mod.PROJECT}/sol-probe "):
        with pytest.raises(AssertionError, match="fixture cards"):
            _bus_cards_on_record(mod, {**meta, "cards": {bad_id: {"keys": [], "first_in": "a" * 40}}}, "")


def test_r5b_a2_a_pre_authored_commit_reaching_the_drained_ref_later_is_the_clone_route_s(tmp_path):
    """0ef79dc9 A2 (DISTINGUISH, pinned like c101e679 A1): B (cutoff - 2) files the card with `rule: Old rule.` and C (cutoff - 1)
    edits it; both were authored before the cutoff, then fast-forwarded onto the drained ref after the snapshot. Offline, commit
    times are the only evidence of when a version reached that ref, and on a ref that only moves by a merge, squash or rebase
    (each dated when it lands) they show it; a fast-forward of pre-authored commits is invisible to them, so offline is clean
    here: the stated limit. The clone route reads the bus tip, where the drain published B's key, and names the duplicate."""
    project, cfg, mod = _r4_project(tmp_path, "r5b2")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    commit(project, {"docs/note.md": "A\n"}, "A\n", env=_at(R5_CUTOFF - 3))
    old = commit(project, {path: _r5b_card(mod, "Old rule.")}, "B\n", env=_at(R5_CUTOFF - 2))
    commit(project, {path: _r5b_card(mod, "New rule.")}, "C\n", env=_at(R5_CUTOFF - 1))
    assert _r4_codes(mod, project) == []   # the stated offline limit
    [it] = [i for i in mod.load_outbox_items(project, old) if i["path"] == path]
    old_key, _block = mod.render_block(it["item"], it["source_commit"], mod.PROJECT)
    probe_id = f"{mod.PROJECT}/sol-freshness-probe"
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text = bus.pinned + f"\n## {probe_id}\nrule: Old rule.\n- **Outbox:** outbox:{old_key} mlv-app:0\n"
    bus.history += f"commit {'f' * 40}\n+## {probe_id}\n"
    on_bus, bus_keys, _tip, snapshot_ct = _bus_cards_on_record(mod, fake_meta, "clone", bus)
    codes = [p.split(" ")[0] for p in tracked_card_id_problems(mod, project, "HEAD", on_bus, bus_keys, retired={}, snapshot_ct=snapshot_ct)]
    assert codes == ["CARD_ID_ALREADY_ON_BUS"]


# ---------- adversary pass dace482c (A1, A2, A4-A9): the literal inputs, RED on dace482c; A3 distinguished (fail closed) ----------

def test_r5c_a1_a_version_whose_config_names_another_outbox_dir_fails_closed(tmp_path):
    """dace482c A1: A (cutoff - 1) sets outbox_dir old-outbox; B (snapshot + 1) files the card there with `Old rule.`, touching
    neither today's outbox nor the config; C (snapshot + 2) moves outbox_dir back and files the id with `New rule.`. The
    version path-limited to today's outbox cannot name B, so the guard fails instead of reading B as A's empty outbox."""
    project, cfg, mod = _r4_project(tmp_path, "r5c1")
    commit(project, {"doctrine-outbox.config.json": json.dumps({**cfg, "outbox_dir": "old-outbox"}), "old-outbox/README.md": "# old\n"},
           "A\n", env=_at(R5_CUTOFF - 1))
    commit(project, {"old-outbox/20261216-sol-probe.md": _r5b_card(mod, "Old rule.")}, "B\n", env=_at(R4_SNAPSHOT + 1))
    commit(project, {"doctrine-outbox.config.json": json.dumps(cfg), f"{cfg['outbox_dir']}/20261216-sol-probe.md": _r5b_card(mod, "New rule.")},
           "C\n", env=_at(R4_SNAPSHOT + 2))
    with pytest.raises(AssertionError, match="outbox_dir"):
        _r4_codes(load_tool(project / "doctrine-outbox.config.json"), project)


def test_r5c_a2_a_current_item_the_drain_refuses_is_no_duplicate(tmp_path):
    """dace482c A2: the bus holds the id under the clean original's key; the tracked item now names an email address, which the
    drain's Law-4 screen refuses before it renders a key, so it never reaches the append and is no duplicate."""
    project, cfg, mod = _r4_project(tmp_path, "r5c2")
    commit(project, {f"{cfg['outbox_dir']}/20261216-sol-probe.md": _r5b_card(mod, "Contact nobody@example.invalid.")}, "refused\n")
    on_bus = {f"{mod.PROJECT}/sol-freshness-probe": {"keys": ["493efaa227c3d244"], "first_in": "a" * 40}}
    assert tracked_card_id_problems(mod, project, "HEAD", on_bus, {"493efaa227c3d244"}, retired={}, snapshot_ct=None) == []


def test_r5c_a4_a_version_bound_for_another_cards_file_is_no_version_of_the_card(tmp_path):
    """dace482c A4: B (snapshot + 1) configures cards_target specs/mlv-app/legacy-cards.md and files the card there; C (snapshot +
    2) restores the target. An append to the legacy file cannot put the id into the judged cards file."""
    project, cfg, mod = _r4_project(tmp_path, "r5c4")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    legacy = f"specs/{mod.PROJECT}/legacy-cards.md"
    commit(project, {"doctrine-outbox.config.json": json.dumps({**cfg, "cards_target": legacy}),
                     path: _r5b_card(mod, "Old rule.").replace(mod.CARDS_TARGET, legacy)}, "B\n", env=_at(R4_SNAPSHOT + 1))
    commit(project, {"doctrine-outbox.config.json": json.dumps(cfg), path: _r5b_card(mod, "Old rule.")}, "C\n", env=_at(R4_SNAPSHOT + 2))
    assert _r4_codes(load_tool(project / "doctrine-outbox.config.json"), project) == []


def test_r5c_a5_a6_only_the_origin_remote_or_a_present_origin_ref_selects_origin_master(tmp_path):
    """dace482c A5: a fetch-only remote named `Origin` (git keeps the subsection's case) is not `origin`: local master answers.
    A6: a loose refs/remotes/origin/master holding `not-a-sha` (for-each-ref drops it) is present and broken: refused."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    real = _real_bus_with(tmp_path / "a5", ("remote.Origin.fetch", "+refs/heads/master:refs/remotes/Origin/master"))
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text, bus.refs, bus.unresolvable = bus.pinned, None, {"refs/remotes/origin/master"}

    def a5_git(clone: str, *args: str) -> str | None:
        return _bus_git(str(real), *args) if args[0] in ("config", "for-each-ref", "symbolic-ref") else bus(clone, *args)

    assert _bus_cards_on_record(mod, fake_meta, "clone", a5_git)[2] == bus.tip
    broken = _real_bus_with(tmp_path / "a6")
    (broken / ".git" / "refs" / "remotes" / "origin").mkdir(parents=True)
    (broken / ".git" / "refs" / "remotes" / "origin" / "master").write_bytes(b"not-a-sha\n")

    def a6_git(clone: str, *args: str) -> str | None:
        real_read = args[0] in ("config", "for-each-ref", "symbolic-ref") or "--git-path" in args
        return _bus_git(str(broken), *args) if real_read else bus(clone, *args)

    with pytest.raises(AssertionError, match="origin/master is present but does not resolve"):
        _bus_cards_on_record(mod, fake_meta, str(broken), a6_git)


def test_r5c_a7_a_non_ascii_promisor_value_is_unknown_and_true():
    """dace482c A7: `0` and U+212A KELVIN SIGN lowercases to `0k` in Python, but git refuses the value: it reads true here."""
    assert _git_bool_true_or_unknown("0K") and _git_bool_true_or_unknown("ı") and not _git_bool_true_or_unknown("0K")


def test_r5c_a8_the_tip_cards_entry_must_be_a_regular_file():
    """dace482c A8: the tip's cards file as an executable blob (100755) or a directory is refused, never read as text."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    for entry in ("100755 blob", "040000 tree", "120000 blob"):
        fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
        bus.tip_text, bus.tip_entry = bus.pinned, entry
        with pytest.raises(AssertionError, match="regular file"):
            _bus_cards_on_record(mod, fake_meta, "clone", bus)


def test_r5c_a9_a_non_utf8_byte_on_the_bus_reads_as_the_validator_reads_it(tmp_path):
    """dace482c A9: a tip card whose rule holds the byte E9 reads with U+FFFD, as the bus validator and the drain read it, never a
    UnicodeDecodeError."""
    real = _real_bus_with(tmp_path)
    (real / "cards.md").write_bytes(b"## mlv-app/latin1-probe\nrule: R\xe9sum\xe9\n")
    git(real, "add", "cards.md")
    git(real, "commit", "-q", "-m", "latin1\n")
    assert "rule: R�sum�" in (_bus_git(str(real), "show", "HEAD:cards.md") or "")


# ---------- adversary pass 258f9418 (A1-A4): the literal inputs, RED on 258f9418 ----------

def test_r6_a1_an_item_the_drain_refuses_is_no_outbox_duplicate(tmp_path):
    """258f9418 A1: empty bus and ledger; 20261215-refused.md (its rule names an email address, which the drain's Law-4 screen
    refuses) and 20261216-good.md share mlv-app/sol-freshness-probe. The drain offers one card, so there is no
    DUPLICATE_CARD_ID_IN_OUTBOX. Control: once the first item is clean too, the two offered items are the duplicate."""
    project, cfg, mod = _r4_project(tmp_path, "r6a1")
    refused, good = f"{cfg['outbox_dir']}/20261215-refused.md", f"{cfg['outbox_dir']}/20261216-good.md"
    commit(project, {refused: _r5b_card(mod, "Contact nobody@example.invalid."), good: _r5b_card(mod, "New rule.")}, "both\n")
    assert tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired={}, snapshot_ct=None) == []
    commit(project, {refused: _r5b_card(mod, "Another rule.")}, "control\n")
    codes = [p.split(" ")[0] for p in tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired={}, snapshot_ct=None)]
    assert codes == ["DUPLICATE_CARD_ID_IN_OUTBOX"]


def test_r6_a2_a_version_whose_cards_target_differs_only_in_case_is_a_version_of_the_card(tmp_path):
    """258f9418 A2: at S+1 cards_target and the item's target are specs/mlv-app/CARDS.md (`Old rule.`); at S+2 the target is
    specs/mlv-app/cards.md again (`New rule.`). On a case-insensitive checkout both name one file, so the old version could
    publish into the judged cards file: CARD_FRESHNESS_UNKNOWN. legacy-cards.md (r5c A4) stays another file."""
    project, cfg, mod = _r4_project(tmp_path, "r6a2")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    upper = mod.CARDS_TARGET.replace("cards.md", "CARDS.md")
    assert upper != mod.CARDS_TARGET
    commit(project, {"doctrine-outbox.config.json": json.dumps({**cfg, "cards_target": upper}),
                     path: _r5b_card(mod, "Old rule.").replace(mod.CARDS_TARGET, upper)}, "S+1\n", env=_at(R4_SNAPSHOT + 1))
    commit(project, {"doctrine-outbox.config.json": json.dumps(cfg), path: _r5b_card(mod, "New rule.")}, "S+2\n", env=_at(R4_SNAPSHOT + 2))
    assert _r4_codes(load_tool(project / "doctrine-outbox.config.json"), project) == ["CARD_FRESHNESS_UNKNOWN"]


def test_r6_a2_every_spelling_the_filesystem_opens_as_the_cards_file_is_the_cards_file(tmp_path):
    """258f9418 A2, differential against the filesystem this runs on: 600 generated spellings of the cards target (case flips,
    `\\` separators, `.` and empty parts, trailing dots and spaces, a `::$DATA` stream, an 8.3-style `~1` name, a precomposed or
    decomposed accent, other names). Wherever the filesystem opens the spelling as the cards file, _same_bus_file says it is the
    same file (it may say so more often: fail closed); a name the filesystem holds as another file is never the cards file."""
    import random
    import unicodedata
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    root = tmp_path / "fs"
    target = root / mod.CARDS_TARGET
    target.parent.mkdir(parents=True)
    target.write_text("## x\n", encoding="utf-8")
    other = root / mod.CARDS_TARGET.replace("cards.md", "legacy-cards.md")
    other.write_text("## y\n", encoding="utf-8")
    rng = random.Random(20261217)
    seen_alias = 0
    for _ in range(600):
        parts = rng.choice([mod.CARDS_TARGET, mod.CARDS_TARGET.replace("cards.md", "legacy-cards.md"),
                            mod.CARDS_TARGET.replace("cards.md", "cardś.md")]).split("/")
        parts = ["".join(c.upper() if rng.random() < 0.3 else c for c in p) for p in parts]
        if rng.random() < 0.2:
            parts.insert(rng.randint(0, len(parts) - 1), rng.choice([".", ""]))
        if rng.random() < 0.2:
            parts[-1] += rng.choice([".", " ", ". ", "..", "::$DATA", ":x"])
        if rng.random() < 0.1:
            parts[-1] = rng.choice(["CARDS~1.MD", "cards~1.md", "cards.md~"])
        spelled = rng.choice(["/", "\\"]).join(parts)
        spelled = unicodedata.normalize(rng.choice(["NFC", "NFD"]), spelled)
        try:
            fs_same = os.path.samefile(os.path.join(str(root), spelled), str(target))
        except (OSError, ValueError):
            fs_same = False
        try:
            fs_other = os.path.samefile(os.path.join(str(root), spelled), str(other))
        except (OSError, ValueError):
            fs_other = False
        ours = _same_bus_file(spelled, mod.CARDS_TARGET)
        seen_alias += fs_same and spelled != mod.CARDS_TARGET
        assert (spelled, fs_same and not ours) == (spelled, False)
        assert (spelled, fs_other and ours and ":" not in spelled) == (spelled, False)
    assert _same_bus_file(mod.CARDS_TARGET, mod.CARDS_TARGET) and not _same_bus_file(
        mod.CARDS_TARGET.replace("cards.md", "legacy-cards.md"), mod.CARDS_TARGET)
    # adversary 6a3d07fb A5: a long name holding a `~` is its own file; an 8.3-shaped part may be any file (fail closed)
    assert not _same_bus_file(mod.CARDS_TARGET.replace("cards.md", "legacy~archive-cards.md"), mod.CARDS_TARGET)
    assert _same_bus_file(mod.CARDS_TARGET.replace("cards.md", "LEGACY~1.MD"), mod.CARDS_TARGET)
    assert seen_alias or sys.platform != "win32", "control: no generated spelling aliased the cards file on a Windows volume"


def test_r6_a3_a_version_only_the_bus_validator_refuses_was_never_published(tmp_path):
    """258f9418 A3: S+1 files mlv-app/sol-freshness-probe with every field and `evidence: anecdotal`; S+2 changes the rule and
    uses `evidence: reported`. The bus validator refuses the old block on its own, so the drain never published it: clean. With
    no node the validator cannot run and the version counts (fail closed). Control: `evidence: reported` at S+1 is
    CARD_FRESHNESS_UNKNOWN either way."""
    for name, evidence in (("bad", "anecdotal"), ("good", "reported")):
        project, cfg, mod = _r4_project(tmp_path, f"r6a3-{name}")
        path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
        commit(project, {path: _r5b_card(mod, "Old rule.").replace("evidence: reported", f"evidence: {evidence}")}, "S+1\n",
               env=_at(R4_SNAPSHOT + 1))
        commit(project, {path: _r5b_card(mod, "New rule.")}, "S+2\n", env=_at(R4_SNAPSHOT + 2))
        refused = name == "bad" and shutil.which("node") is not None
        assert (name, _r4_codes(mod, project)) == (name, [] if refused else ["CARD_FRESHNESS_UNKNOWN"])


@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
def test_r6_a3_the_validator_verdict_on_a_block_holds_whatever_the_file_before_it_holds():
    """258f9418 A3 and b8f7e762 A3, differential: 300 generated card blocks (fields missing, repeated, misspelled or empty; bad
    evidence; bad, foreign or over-long headings; extra bold notes; a second card, or the same heading again; an `applies` the
    roster lacks; a `no-card:` row, well formed or bare), each rendered by the drain and appended as the drain appends it to a
    generated valid cards file. _bus_validator_refuses names a block exactly when the vendored validator, over that whole file,
    puts an error on one of the block's own rows for a reason other than the roster (a duplicate inside the block included).
    Both node runs strip NODE_OPTIONS and NODE_PATH, as the drain does (b8f7e762 A8)."""
    import random
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    rng = random.Random(20261217)
    fields = ["rule: r.", "mechanism: m.", "check: c.", "supersedes: none", "evidence: reported"]
    blocks, files = [], []
    for n in range(300):
        rows = [f"## {rng.choice([mod.PROJECT, mod.PROJECT, 'other-app'])}/{rng.choice(['c', 'b-' + 'x' * 70, '-bad', 'c'])}{n}"]
        body = [f for f in fields if rng.random() < 0.93]
        body += rng.sample(["evidence: anecdotal", "rule: twice.", "- **Where:** here", "- **Aplies to:** x", "unknown: x",
                            "applies: nobody-app", "check:", f"no-card: T{n + 1} why", "  continued", f"## {mod.PROJECT}/d{n}",
                            "mechanism: more.", "no-card:", rows[0], rows[0] + "\n" + "\n".join(fields)], k=rng.randint(0, 2))
        rng.shuffle(body)
        item = {"meta": {"target": mod.CARDS_TARGET}, "body": "\n".join(rows + body) + "\n"}
        _key, block = mod.render_block(item, "a" * 40, mod.PROJECT)
        prefix = "# Cards\n" + "".join(f"\n## {mod.PROJECT}/p{n}-{i}\n" + "\n".join(fields) + "\n" for i in range(rng.randint(0, 3)))
        blocks.append((mod.PROJECT, block))
        # appended as append_block_to_file appends it: after one blank row
        files.append(prefix + ("\n" if prefix.endswith("\n") and not prefix.endswith("\n\n") else "") + block)
        assert block.startswith("## "), "the drain's card block starts at its heading row (render_block, _from_heading_row)"
    # the block's first row in the whole file (1-based), from which every row is the block's own
    starts = [f[:len(f) - len(b)].count("\n") + 1 for f, (_p, b) in zip(files, blocks)]
    script = (f"import {{ readFileSync }} from 'node:fs'; import {{ parseCardsFile }} from '{VALIDATE_CARDS_MJS.as_uri()}';\n"
              "const cases = JSON.parse(readFileSync(0, 'utf8'));\n"
              "process.stdout.write(JSON.stringify(cases.map(([text, start, project]) => parseCardsFile(text, project, [project])\n"
              "  .errors.some((e) => e.line >= start && !e.reason.startsWith('applies names ')))));\n")
    stripped = {k: v for k, v in os.environ.items() if k.upper() not in mod.CARD_VALIDATOR_STRIPPED_ENV}
    oracle = subprocess.run([shutil.which("node"), "--input-type=module", "-e", script],
                            input=json.dumps([[f, s, p] for f, s, (p, _b) in zip(files, starts, blocks)]),
                            capture_output=True, text=True, encoding="utf-8", timeout=180, env=stripped)
    assert oracle.returncode == 0, oracle.stderr
    want = json.loads(oracle.stdout)
    got = _bus_validator_refuses(blocks, mod.CARD_VALIDATOR_STRIPPED_ENV)
    assert got == want
    assert any(want) and not all(want), "control: the generated blocks hold both verdicts"


def test_r6_a4_a_remote_named_origin_dot_something_is_not_origin(tmp_path):
    """258f9418 A4: a full clone with readable local master, no origin/master and a sole remote `origin.archive` whose URL is
    file:///read-only/bus. remote.origin.archive.url configures the remote `origin.archive`, so local master answers.
    Control: remote.origin.url does name origin, and its absent origin/master is refused."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    for name, key, ok in (("a4", "remote.origin.archive.url", True), ("control", "remote.origin.url", False)):
        real = _real_bus_with(tmp_path / name, (key, "file:///read-only/bus"))
        fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
        bus.tip_text, bus.refs, bus.unresolvable = bus.pinned, ["refs/heads/master"], {"refs/remotes/origin/master"}

        def run_git(clone: str, *args: str, bus=bus, real=real) -> str | None:
            return _bus_git(str(real), *args) if args[0] in ("config", "symbolic-ref") else bus(clone, *args)

        if ok:
            assert _bus_cards_on_record(mod, fake_meta, "clone", run_git)[2] == bus.tip
        else:
            with pytest.raises(AssertionError, match="origin/master is present but does not resolve"):
                _bus_cards_on_record(mod, fake_meta, "clone", run_git)


def test_r6_a4_the_origin_remote_is_read_as_git_reads_remote_names_on_generated_configs(tmp_path):
    """258f9418 A4, differential against git itself: 120 generated configs, each a few remotes with names such as origin,
    origin.archive, Origin, origin2, o.rigin and a.origin, each with a url (so `git remote` lists every configured remote: it
    leaves out one with no url, which the reader counts as origin on purpose, 0ef79dc9 A8) and maybe a fetch, pushurl or tagopt
    row. _config_names_origin(the NUL-framed listing) is True exactly when `git remote` lists a remote named origin."""
    import random
    rng = random.Random(20261217)
    names = ["origin", "origin.archive", "Origin", "origin2", "o.rigin", "a.origin", "origin.x.y", "xorigin", "ORIGIN.archive"]
    extra = [("fetch", "+refs/heads/*:refs/x/*"), ("pushurl", "file:///y"), ("tagopt", "--no-tags")]
    for n in range(120):
        repo = tmp_path / f"cfg{n}"
        subprocess.run(["git", "init", "-q", str(repo)], check=True, capture_output=True, text=True)
        for remote in rng.sample(names, k=rng.randint(1, 3)):
            for key, value in [("url", "file:///x")] + rng.sample(extra, k=rng.randint(0, 2)):
                git(repo, "config", "--", f"remote.{remote}.{key}", value)
        listing = _bus_git(str(repo), "config", "--list", "-z")
        remotes = (_bus_git(str(repo), "remote") or "").split()
        assert (n, _config_names_origin(_config_records(listing or ""))) == (n, "origin" in remotes)


# ---------- adversary pass b8f7e762 (A1-A8, A10): the literal inputs, RED on b8f7e762 ----------

def _r6b_card(mod, rule: str, source_commit: str = "PENDING") -> str:
    return _r5b_card(mod, rule).replace("source_commit: PENDING", f"source_commit: {source_commit}")


def test_r6b_a1_a_block_the_validator_refuses_on_its_own_is_no_outbox_duplicate(tmp_path):
    """b8f7e762 A1: empty bus and ledger; 20261215-sol-probe.md (evidence: anecdotal) and 20261216-sol-probe.md (rule: New.) share
    mlv-app/sol-freshness-probe, both with source_commit a*40. The validator refuses the first block on its own, so the drain
    keeps only the second: no duplicate (with no node the guard cannot tell, and names it: fail closed)."""
    project, cfg, mod = _r4_project(tmp_path, "r6b1")
    commit(project, {f"{cfg['outbox_dir']}/20261215-sol-probe.md": _r6b_card(mod, "R.", "a" * 40).replace("evidence: reported", "evidence: anecdotal"),
                     f"{cfg['outbox_dir']}/20261216-sol-probe.md": _r6b_card(mod, "New.", "a" * 40)}, "both\n")
    codes = [p.split(" ")[0] for p in tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired={}, snapshot_ct=None)]
    assert codes == ([] if shutil.which("node") else ["DUPLICATE_CARD_ID_IN_OUTBOX"])


def test_r6b_a2_two_identical_items_whose_key_the_bus_holds_append_nothing(tmp_path):
    """b8f7e762 A2: the valid card at two file names, byte-identical, source_commit a*40; the bus holds its exact marker under
    mlv-app/sol-freshness-probe. The drain reads both as already sent and appends neither: no problem. Control: with the key
    off the bus, the two would both append, and the pair is the duplicate."""
    project, cfg, mod = _r4_project(tmp_path, "r6b2")
    text = _r6b_card(mod, "New.", "a" * 40)
    paths = [f"{cfg['outbox_dir']}/20261215-sol-probe.md", f"{cfg['outbox_dir']}/20261216-sol-probe.md"]
    commit(project, {p: text for p in paths}, "twins\n")
    keys = {mod.render_block(i["item"], i["source_commit"], mod.PROJECT)[0] for i in mod.load_outbox_items(project, "HEAD") if i["path"] in paths}
    assert len(keys) == 1
    probe = f"{mod.PROJECT}/sol-freshness-probe"
    assert tracked_card_id_problems(mod, project, "HEAD", {probe: {"keys": sorted(keys), "first_in": "b" * 40}}, keys, retired={},
                                    snapshot_ct=None) == []
    codes = [p.split(" ")[0] for p in tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired={}, snapshot_ct=None)]
    assert codes == ["DUPLICATE_CARD_ID_IN_OUTBOX"]


def test_r6b_a3_a_version_with_a_bare_no_card_row_or_a_repeated_card_was_never_published(tmp_path):
    """b8f7e762 A3: at S+1 the valid card with (1) a bare `no-card:` row at the end of its body, or (2) its heading and five fields
    repeated in the same body; at S+2 the single valid card with `rule: New.`. The validator refuses each old block on its own
    rows (a malformed no-card row and the outbox note after it, both with no card; a duplicate inside the block), so neither
    was ever published: clean with node, CARD_FRESHNESS_UNKNOWN without it (fail closed)."""
    for name in ("no-card", "repeat"):
        project, cfg, mod = _r4_project(tmp_path, f"r6b3-{name}")
        path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
        old = _r5b_card(mod, "R.")
        old = old + "no-card:\n" if name == "no-card" else old + old.split("---\n", 2)[2]
        commit(project, {path: old}, "S+1\n", env=_at(R4_SNAPSHOT + 1))
        commit(project, {path: _r5b_card(mod, "New.")}, "S+2\n", env=_at(R4_SNAPSHOT + 2))
        assert (name, _r4_codes(mod, project)) == (name, [] if shutil.which("node") else ["CARD_FRESHNESS_UNKNOWN"])


def test_r6b_a4_a_tag_named_like_origin_master_is_not_origin_master(tmp_path):
    """b8f7e762 A4: a full clone with remote.origin.url, no refs/remotes/origin/master, and a lightweight tag
    refs/tags/refs/remotes/origin/master. A revision lookup would answer from the tag; the reader refuses instead."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    real = _real_bus_with(tmp_path, ("remote.origin.url", "file:///read-only/bus"))
    git(real, "tag", "refs/remotes/origin/master", "HEAD")
    assert _bus_git(str(real), "rev-parse", "--verify", "--quiet", "refs/remotes/origin/master^{commit}") is not None, "control: DWIM"
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text = bus.pinned

    def run_git(clone: str, *args: str) -> str | None:
        real_read = args[0] in ("config", "for-each-ref", "symbolic-ref", "rev-parse", "show-ref") or "--git-path" in args
        return _bus_git(str(real), *args) if real_read else bus(clone, *args)

    with pytest.raises(AssertionError, match="origin/master is present but does not resolve"):
        _bus_cards_on_record(mod, fake_meta, "clone", run_git)


def test_r6b_a5_a_promisor_key_with_no_remote_or_another_extension_is_no_partial_clone():
    """b8f7e762 A5: `remote.promisor=true`, `remote.partialclonefilter=blob:none` (no remote subsection) and
    `extensions.partialclonearchive=unused` (another key) leave a full clone readable; extensions.partialclone and a named
    remote's promisor still refuse it."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    for row, partial in (("remote.promisor=true", False), ("remote.partialclonefilter=blob:none", False),
                         ("extensions.partialclonearchive=unused", False), ("extensions.partialclone=origin", True),
                         ("remote.origin.archive.promisor=true", True)):
        fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
        bus.tip_text, bus.refs = bus.pinned, ["refs/heads/master"]
        bus.config = f"core.bare=false\n{row}\n"
        if partial:
            with pytest.raises(AssertionError, match="partial clone"):
                _bus_cards_on_record(mod, fake_meta, "clone", bus)
        else:
            assert (row, _bus_cards_on_record(mod, fake_meta, "clone", bus)[2]) == (row, bus.tip)


def test_r6b_a5_partial_clone_keys_are_read_as_git_reads_them_on_generated_configs(tmp_path):
    """b8f7e762 A5, differential against git: 80 generated configs of extensions.partialclone, extensions.partialclonearchive,
    remote.promisor, remote.partialclonefilter and remote.<name>.promisor / .partialclonefilter rows (names with dots and case,
    every named remote given a url). _partial_clone_rows is non-empty exactly when git itself reads extensions.partialclone, or
    a remote `git remote` lists whose promisor `git config --type=bool` reads true or which has a partialclonefilter."""
    import random
    rng = random.Random(20261217)
    names = ["origin", "origin.archive", "Origin", "fork"]
    for n in range(80):
        repo = tmp_path / f"pc{n}"
        subprocess.run(["git", "init", "-q", str(repo)], check=True, capture_output=True, text=True)
        rows = rng.sample([("extensions.partialclone", "origin"), ("extensions.partialclonearchive", "x"), ("remote.promisor", "true"),
                           ("remote.partialclonefilter", "blob:none")] + [(f"remote.{r}.{k}", v) for r in names
                          for k, v in (("promisor", "true"), ("promisor", "false"), ("partialclonefilter", "blob:none"))], k=rng.randint(0, 3))
        for key, value in rows:
            git(repo, "config", "--", key, value)
        for r in {k.split(".", 1)[1].rsplit(".", 1)[0] for k, _v in rows if k.count(".") >= 2 and k.startswith("remote.")}:
            git(repo, "config", "--", f"remote.{r}.url", "file:///x")
        want = _bus_git(str(repo), "config", "--get", "extensions.partialclone") is not None
        for r in (_bus_git(str(repo), "remote") or "").split():
            promisor = subprocess.run(["git", "-C", str(repo), "config", "--type=bool", f"remote.{r}.promisor"], capture_output=True, text=True)
            want = want or promisor.stdout.strip() == "true" or _bus_git(str(repo), "config", "--get", f"remote.{r}.partialclonefilter") is not None
        assert (n, rows, bool(_partial_clone_rows(_config_records(_bus_git(str(repo), "config", "--list", "-z") or "")))) == (n, rows, want)


def test_r6b_a6_the_snapshot_digest_is_over_the_file_bytes_not_the_replacement_text():
    """b8f7e762 A6: the pinned cards file holds the bytes 52 E9 73 75 6D E9 in a rule value; sha256_lf is the digest of the raw LF
    bytes. The reader accepts it (and refuses the digest of the U+FFFD text)."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    first = next(iter(fake_meta["cards"]))
    raw = bus.pinned.encode("utf-8").replace(f"## {first}\n".encode("utf-8"), f"## {first}\n".encode("utf-8") + b"rule: R\xe9sum\xe9\n", 1)
    text = raw.decode("utf-8", errors="replace")
    bus.pinned = bus.tip_text = text

    def run_git(clone: str, *args: str) -> str | None:
        out = bus(clone, *args)
        return _GitText(out, out.encode("utf-8").replace("R�sum�".encode("utf-8"), b"R\xe9sum\xe9")) if args[0] == "show" and out else out

    good = {**fake_meta, "sha256_lf": hashlib.sha256(raw).hexdigest()}
    assert _bus_cards_on_record(mod, good, "clone", run_git)[2] == bus.tip
    with pytest.raises(AssertionError, match="sha256_lf"):
        _bus_cards_on_record(mod, {**fake_meta, "sha256_lf": hashlib.sha256(text.encode("utf-8")).hexdigest()}, "clone", run_git)


def test_r6b_a7_a_version_whose_tool_is_absent_was_never_published(tmp_path):
    """b8f7e762 A7: at S+1 the committed config names tool_rel tools/coordination/absent-outbox.py (no such file, no tool_pin)
    and files the valid card; at S+2 tool_rel is restored and the rule changed. The drain's preflight answers Unknown
    (TOOL_ABSENT_AT_REF) on the old checkout, so that version published nothing: clean."""
    project, cfg, mod = _r4_project(tmp_path, "r6b7")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    commit(project, {"doctrine-outbox.config.json": json.dumps({**cfg, "tool_rel": "tools/coordination/absent-outbox.py"}),
                     path: _r5b_card(mod, "R.")}, "S+1\n", env=_at(R4_SNAPSHOT + 1))
    commit(project, {"doctrine-outbox.config.json": json.dumps(cfg), path: _r5b_card(mod, "New.")}, "S+2\n", env=_at(R4_SNAPSHOT + 2))
    assert _r4_codes(load_tool(project / "doctrine-outbox.config.json"), project) == []


def test_r6b_a8_the_validator_runs_without_an_inherited_node_options(tmp_path, monkeypatch):
    """b8f7e762 A8: NODE_OPTIONS=--require=./missing-node-telemetry.cjs (absent). The guard's validator run strips it, as the
    drain does, so a valid re-keyed version still reads as publishable: CARD_FRESHNESS_UNKNOWN, not a crash."""
    project, cfg, mod = _r4_project(tmp_path, "r6b8")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    commit(project, {path: _r5b_card(mod, "R.")}, "S+1\n", env=_at(R4_SNAPSHOT + 1))
    commit(project, {path: _r5b_card(mod, "New.")}, "S+2\n", env=_at(R4_SNAPSHOT + 2))
    monkeypatch.setenv("NODE_OPTIONS", "--require=./missing-node-telemetry.cjs")
    assert _r4_codes(mod, project) == ["CARD_FRESHNESS_UNKNOWN"]


def test_r6b_a10_a_malformed_cards_mapping_is_refused_as_a_fixture_error():
    """b8f7e762 A10 (advisory): cards=[{}] or a card record that is None is an AssertionError naming the fixture, not an
    AttributeError."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    for bad in ([{}], {f"{mod.PROJECT}/probe": None}):
        with pytest.raises(AssertionError, match="fixture cards"):
            _bus_cards_on_record(mod, {**meta, "cards": bad}, "")


# ---------- adversary pass 6a3d07fb (A1, A2, A4-A7): the literal inputs, RED on 6a3d07fb; A3 distinguished ----------

def test_r6c_a1_a_version_carried_on_to_a_commit_that_restores_the_tool_counts(tmp_path):
    """6a3d07fb A1: A (init) has the config and README; B (S+1) removes the tool file and files `Old rule.`; C (S+2) restores
    only the tool file, so it carries B's outbox and the drain can publish the old key there; D (S+3) changes the rule. The
    version counts: CARD_FRESHNESS_UNKNOWN."""
    project, cfg, mod = _r4_project(tmp_path, "r6c1")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    git(project, "rm", "-q", cfg["tool_rel"])
    commit(project, {path: _r5b_card(mod, "Old rule.")}, "B\n", env=_at(R4_SNAPSHOT + 1))
    commit(project, {cfg["tool_rel"]: "# the tool\n"}, "C\n", env=_at(R4_SNAPSHOT + 2))
    commit(project, {path: _r5b_card(mod, "New rule.")}, "D\n", env=_at(R4_SNAPSHOT + 3))
    assert _r4_codes(mod, project) == ["CARD_FRESHNESS_UNKNOWN"]


def test_r6c_a2_a_head_the_drain_answers_unknown_at_names_no_duplicate(tmp_path):
    """6a3d07fb A2: the committed and live config set tool_pin doctrine-outbox with no factory-pins entry, so the drain's
    preflight answers Unknown at HEAD and publishes nothing. The guard fails instead of naming CARD_ID_ALREADY_ON_BUS."""
    project, cfg, _mod = _r4_project(tmp_path, "r6c2")
    pinned = {**cfg, "tool_pin": "doctrine-outbox"}
    commit(project, {"doctrine-outbox.config.json": json.dumps(pinned)}, "pin\n")
    mod = load_tool(project / "doctrine-outbox.config.json")
    commit(project, {f"{cfg['outbox_dir']}/20261216-sol-probe.md": _r6b_card(mod, "New rule.", "a" * 40)}, "card\n")
    probe = f"{mod.PROJECT}/sol-freshness-probe"
    with pytest.raises(AssertionError, match="Unknown"):
        tracked_card_id_problems(mod, project, "HEAD", {probe: {"keys": ["0" * 16], "first_in": "b" * 40}}, {"0" * 16}, retired={},
                                 snapshot_ct=None)


def test_r6c_a4_a_symbolic_origin_master_that_resolves_answers_the_clone_route(tmp_path):
    """6a3d07fb A4: refs/remotes/origin/master holds `ref: refs/remotes/mirror/master`, which resolves to the tip; remote.origin.url
    is set. The reader answers from that tip instead of refusing the symbolic ref."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    real = _real_bus_with(tmp_path, ("remote.origin.url", "file:///read-only/bus"))
    git(real, "update-ref", "refs/remotes/mirror/master", "HEAD")
    git(real, "symbolic-ref", "refs/remotes/origin/master", "refs/remotes/mirror/master")
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text, bus.tip = bus.pinned, git(real, "rev-parse", "HEAD")

    def run_git(clone: str, *args: str) -> str | None:
        real_read = args[0] in ("config", "for-each-ref", "symbolic-ref", "rev-parse", "show-ref") or "--git-path" in args
        return _bus_git(str(real), *args) if real_read else bus(clone, *args)

    assert _bus_cards_on_record(mod, fake_meta, "clone", run_git)[2] == bus.tip


def test_r6c_a6_the_tip_is_read_from_the_one_exact_ref_read():
    """6a3d07fb A6: show-ref reads origin/master as T1; a later revision lookup of the name would answer T2 (the ref moved, or a
    tag took its place). The reader resolves the name once and reads the commit from that object id: T1."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text = bus.pinned

    def run_git(clone: str, *args: str) -> str | None:
        if args[0] == "rev-parse" and args[-1] == "refs/remotes/origin/master^{commit}":
            return "7" * 40 + "\n"
        return bus(clone, *args)

    assert _bus_cards_on_record(mod, fake_meta, "clone", run_git)[2] == bus.tip


def test_r6c_a7_the_tool_check_lists_the_tree_and_a_failed_listing_is_never_absence(tmp_path):
    """6a3d07fb A7: the per-commit tool check. A listing that fails raises GitError (never 'absent'); a tree without tool_rel is
    absent, and so is a tree without the pin files under a tool_pin, as the drain's preflight answers (52f1ffb5 A5 corrects the
    old 'a pinned config always may run'; test_r9_a5_the_pin_check_answers_as_the_drains_preflight_on_every_pins_file)."""
    project, cfg, mod = _r4_project(tmp_path, "r6c7")
    head = git(project, "rev-parse", "HEAD")
    assert _tool_may_run_at(mod, project, head)
    with pytest.raises(mod.GitError):
        _tool_may_run_at(mod, project, "e" * 40)
    git(project, "rm", "-q", cfg["tool_rel"])
    gone = commit(project, {}, "no tool\n")
    assert not _tool_may_run_at(mod, project, gone)
    pinned = load_tool(project / "doctrine-outbox.config.json")
    pinned.TOOL_PIN = "doctrine-outbox"
    assert not _tool_may_run_at(pinned, project, gone)


# ---------- adversary pass 8214b669 (A1-A4, A6): the literal inputs, RED on 8214b669 ----------

def test_r7_a1_a_version_that_reached_the_line_after_a_commit_dated_past_the_cutoff_counts_whatever_its_own_date(tmp_path):
    """8214b669 A1: snapshot S (R4_SNAPSHOT), cutoff S-86400. First-parent A (S+1) touches the outbox with no card, B (cutoff-1)
    files mlv-app/sol-freshness-probe `rule: Old.`, C (cutoff-2) changes the rule to `New.`, D (S+2) carries C. B reached the line
    after A, which is dated past the cutoff, so the drain may have published B since: CARD_FRESHNESS_UNKNOWN. Both cards carry
    the explicit source commit 1*40. Control: A dated before the cutoff too leaves B older than the window: clean."""
    for name, a_ct, want in (("after", R4_SNAPSHOT + 1, ["CARD_FRESHNESS_UNKNOWN"]), ("control", R5_CUTOFF - 3, [])):
        project, cfg, mod = _r4_project(tmp_path, f"r7a1-{name}")
        path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
        commit(project, {f"{cfg['outbox_dir']}/README.md": "# outbox, edited\n"}, "A\n", env=_at(a_ct))
        commit(project, {path: _r6b_card(mod, "Old.", "1" * 40)}, "B\n", env=_at(R5_CUTOFF - 1))
        commit(project, {path: _r6b_card(mod, "New.", "1" * 40)}, "C\n", env=_at(R5_CUTOFF - 2))
        commit(project, {"notes.txt": "D\n"}, "D\n", env=_at(R4_SNAPSHOT + 2))
        assert (name, _r4_codes(mod, project)) == (name, want)


def test_r7_a2_a_version_whose_tool_rel_the_drains_read_does_not_find_was_never_published(tmp_path):
    """8214b669 A2: at S+1 the committed config spells tool_rel with `\\` (no tool_pin) and files `rule: Old.`; at S+2 the slash
    spelling is back and the rule is New. The tree stores the slash path. The drain's preflight reads the tool as
    `git cat-file -e <commit>:<tool_rel>`, which finds no entry for the backslash spelling (a Windows pathspec listing does
    find one), so that version published nothing: clean."""
    project, cfg, mod = _r4_project(tmp_path, "r7a2")
    path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
    back = cfg["tool_rel"].replace("/", "\\")
    commit(project, {"doctrine-outbox.config.json": json.dumps({**cfg, "tool_rel": back}), path: _r5b_card(mod, "Old.")}, "S+1\n",
           env=_at(R4_SNAPSHOT + 1))
    s1 = git(project, "rev-parse", "HEAD")
    assert subprocess.run(["git", "-C", str(project), "cat-file", "-e", f"{s1}:{back}"], capture_output=True).returncode != 0, (
        "control: the drain's own read finds no tool at the backslash spelling")
    commit(project, {"doctrine-outbox.config.json": json.dumps(cfg), path: _r5b_card(mod, "New.")}, "S+2\n", env=_at(R4_SNAPSHOT + 2))
    assert _r4_codes(load_tool(project / "doctrine-outbox.config.json"), project) == []


def test_r7_a2_the_tool_check_answers_as_the_drains_preflight_on_generated_spellings(tmp_path):
    """8214b669 A2, differential against the drain: 40 generated tool_rel spellings (the stored path; `\\` separators; `./`, `//`,
    a leading or trailing `/`; a `..` detour; case flips; a trailing dot; another name). _tool_may_run_at answers True exactly
    when the drain's own preflight (require_tool_at_ref) gets past the tool at that commit. A blob the tree names but that
    does not read is a read failure (GitError), never absence."""
    import random
    project, cfg, mod = _r4_project(tmp_path, "r7a2d")
    head = git(project, "rev-parse", "HEAD")
    rng = random.Random(20261217)
    stored = cfg["tool_rel"]
    seen = {True: 0, False: 0}
    for _ in range(40):
        parts = stored.split("/")
        if rng.random() < 0.2:
            parts = ["".join(c.upper() if rng.random() < 0.3 else c for c in p) for p in parts]
        if rng.random() < 0.15:
            parts.insert(1, "..")
            parts.insert(1, parts[0])
        if rng.random() < 0.1:
            parts[-1] += "."
        if rng.random() < 0.1:
            parts[-1] = "absent-outbox.py"
        spelled = rng.choice(["/", "/", "\\", "//"]).join(parts)
        spelled = rng.choice(["", "", "./", "/"]) + spelled + rng.choice(["", "", "", "/"])
        mod.TOOL_REL = spelled
        try:
            mod.require_tool_at_ref(project, head)
            drain_runs = True
        except mod.Unknown:
            drain_runs = False
        ours = _tool_may_run_at(mod, project, head)
        seen[drain_runs] += 1
        assert (spelled, ours) == (spelled, drain_runs)
    assert seen[True] and seen[False], f"control: the spellings hold both answers {seen}"
    # a tree naming the tool whose blob does not read: the read failed, it is not absence
    mod.TOOL_REL = stored
    blob = git(project, "rev-parse", f"{head}:{stored}")
    obj = project / ".git" / "objects" / blob[:2] / blob[2:]
    assert obj.is_file(), "control: the tool blob is a loose object"
    obj.chmod(0o644)
    obj.unlink()
    with pytest.raises(mod.GitError):
        _tool_may_run_at(mod, project, head)


def _r7_item(mod, body: str) -> str:
    return f"---\ntarget: {mod.CARDS_TARGET}\nkind: trap\nsource_commit: {'a' * 40}\nlaw4: attested\n---\n" + _r6_valid_cards(body)


def test_r7_a3_on_the_clone_route_a_block_the_tip_refuses_is_no_outbox_duplicate(tmp_path):
    """8214b669 A3: the tip holds `no-card: T101 Already explained.`. The first item carries a valid mlv-app/sol-shared, then
    `no-card: T101 Explained here too.`, then a valid mlv-app/sol-extra; the second item carries a valid mlv-app/sol-shared with
    another rule. The drain validates each block against the tip (invalid_cards): the first is refused for the repeated
    no-card T101, the second appends, so there is no DUPLICATE_CARD_ID_IN_OUTBOX. Without node the guard cannot tell and names
    it (fail closed). Controls: a tip without T101 makes the two blocks the duplicate; offline (no tip text) the tip's
    no-card rows are unknown and the pair is named (DISTINGUISH 6a3d07fb A3, fail closed)."""
    project, cfg, mod = _r4_project(tmp_path, "r7a3")
    shared, extra = f"## {mod.PROJECT}/sol-shared", f"## {mod.PROJECT}/sol-extra"
    commit(project, {f"{cfg['outbox_dir']}/20261215-sol-first.md": _r7_item(mod, f"{shared}\nrule: First.\nno-card: T101 Explained here too.\n"
                                                                             f"{extra}\nrule: Extra.\n"),
                     f"{cfg['outbox_dir']}/20261216-sol-second.md": _r7_item(mod, f"{shared}\nrule: Second.\n")}, "both\n")

    def codes(tip_text: str | None) -> list[str]:
        return [p.split(" ")[0] for p in tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired={}, snapshot_ct=None,
                                                                  tip_text=tip_text, spec_files=["specs/mlv-app.md"])]

    assert codes(mod.CARDS_TITLE + "\nno-card: T101 Already explained.\n") == ([] if shutil.which("node") else ["DUPLICATE_CARD_ID_IN_OUTBOX"])
    assert codes(mod.CARDS_TITLE) == ["DUPLICATE_CARD_ID_IN_OUTBOX"]
    assert codes(None) == ["DUPLICATE_CARD_ID_IN_OUTBOX"]


@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
def test_r7_a3_the_tip_verdict_is_exact_and_never_suppresses_a_block_the_drain_would_append(tmp_path):
    """8214b669 A3 and 68123c08 A1, differential: 120 generated cases, each a valid tip (the title, then valid cards and no-card
    rows) and one to four blocks the drain rendered (valid cards from a small id pool, a no-card row from a small pool, a bad
    field, a foreign heading, an `applies` naming a peer on the roster or a retired one off it). Exact: _bus_validator_against_tip gives,
    per block, what the vendored validator says about the block's own rows when the drain's append_block_to_file appends it
    to the tip alone (refused for a reason other than a duplicate card id or the roster; a duplicate of a card id the tip
    holds). Sound: a block it marks either way is refused by the drain's own sequential run (invalid_cards: each block against
    the tip plus the blocks kept before it) under the tip's roster, so the guard never drops a block the drain would append, and
    `kept` is that run's own answer, block by block (52f1ffb5 A2, A3). A tip the validator already refuses is reported as such
    (68123c08 A2)."""
    import random
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    rng = random.Random(20261218)
    fields = R6_CARD_FIELDS.rstrip("\n").split("\n")
    cases: list[tuple[str, list[str]]] = []
    for n in range(120):
        tip = mod.CARDS_TITLE
        for i in range(rng.randint(0, 3)):
            tip += rng.choice([f"\n## {mod.PROJECT}/t{rng.randint(0, 3)}-{n}-{i}\nrule: t.\n" + "\n".join(fields) + "\n",
                               f"\nno-card: T{rng.randint(100, 103)}{n}{i} tip reason.\n"])
        blocks = []
        for _j in range(rng.randint(1, 4)):
            rows = [f"## {mod.PROJECT}/s{rng.randint(0, 2)}", "rule: s."] + fields
            rows += rng.sample([f"no-card: T{rng.randint(100, 103)}{n}0 block reason.", "unknown: x", f"## other-app/s{n}",
                                f"## {mod.PROJECT}/t0-{n}-0\nrule: t.\n" + "\n".join(fields), "evidence: reported",
                                "applies: peer-app", "applies: retired-app"], k=rng.randint(0, 2))
            if rng.random() < 0.4:   # a no-card row a valid card closes, so the block stands on its own
                rows += [f"no-card: T{rng.randint(100, 101)}{n}0 block reason.", f"## {mod.PROJECT}/end-{n}-{_j}", "rule: s."] + fields
            item = {"meta": {"target": mod.CARDS_TARGET}, "body": "\n".join(rows) + "\n"}
            blocks.append(mod.render_block(item, "a" * 40, mod.PROJECT)[1])
        cases.append((tip, blocks))
    stripped = {k: v for k, v in os.environ.items() if k.upper() not in mod.CARD_VALIDATOR_STRIPPED_ENV}
    # per case: [refused for another reason, a duplicate of a card id the tip holds, any error on the block's rows]
    script = (f"import {{ readFileSync }} from 'node:fs'; import {{ parseCardsFile }} from '{VALIDATE_CARDS_MJS.as_uri()}';\n"
              "const cases = JSON.parse(readFileSync(0, 'utf8'));\n"
              "process.stdout.write(JSON.stringify(cases.map(([text, start, project, roster]) => {\n"
              "  const own = parseCardsFile(text, project, roster).errors.filter((e) => e.line >= start);\n"
              "  const dup = (e) => e.reason.startsWith('duplicate card id');\n"
              "  const first = (e) => Number((/first at line (\\d+)/.exec(e.reason) || [0, 0])[1]);\n"
              "  return [own.some((e) => !dup(e) && !e.reason.startsWith('applies names ')), own.some((e) => dup(e) && first(e) < start),\n"
              "          own.length > 0];\n"
              "})));\n")
    trial = tmp_path / "trial.md"

    def compose(before: str, block: str) -> tuple[str, int]:
        """`block` appended to `before` by the drain's own append_block_to_file, and the block's first row (1-based)."""
        trial.write_bytes(before.encode("utf-8"))
        mod.append_block_to_file(trial, block)
        text = trial.read_bytes().decode("utf-8")
        return text, text[:len(text) - len(block)].count("\n") + 1

    def oracle(rows: list[list]) -> list[list[bool]]:
        run = subprocess.run([shutil.which("node"), "--input-type=module", "-e", script], input=json.dumps(rows),
                             capture_output=True, text=True, encoding="utf-8", timeout=180, env=stripped)
        assert run.returncode == 0, run.stderr
        return json.loads(run.stdout)

    # the exact answer: each block against the tip alone, with the roster the guard knows ([project])
    owner = [k for k, (_tip, blocks) in enumerate(cases) for _block in blocks]
    alone = oracle([[*compose(tip, block), mod.PROJECT, [mod.PROJECT]] for tip, blocks in cases for block in blocks])
    want: list[list[tuple[bool, bool]]] = [[] for _ in cases]
    for k, (other, dup_tip, _any) in zip(owner, alone):
        want[k].append((other, dup_tip))
    specs = [f"specs/{mod.PROJECT}.md", "specs/peer-app.md", "specs/fleet-x.md", "specs/notes.txt"]   # the roster: mlv-app, peer-app
    got = [_bus_validator_against_tip(tip, mod.PROJECT, blocks, specs, mod.CARD_VALIDATOR_STRIPPED_ENV) for tip, blocks in cases]
    assert [(refused, [(v.other, v.dup_tip) for v in rows]) for refused, rows in got] == [(False, w) for w in want]
    # against the drain's own run: invalid_cards in order, each block appended to the tip plus the blocks kept before it, with the
    # tip's roster; the block it keeps is the one `kept` says, and a block the guard suppresses is one the drain refuses
    kept = [tip for tip, _blocks in cases]
    seq: list[list[bool]] = [[] for _ in cases]
    for step in range(4):
        live = [k for k, (_tip, blocks) in enumerate(cases) if step < len(blocks)]
        if not live:
            break
        composed = [compose(kept[k], cases[k][1][step]) for k in live]
        verdicts = oracle([[text, start, mod.PROJECT, [mod.PROJECT, "peer-app"]] for text, start in composed])
        for k, (text, _start), (_other, _dup, refused) in zip(live, composed, verdicts):
            seq[k].append(refused)
            kept[k] = kept[k] if refused else text
    unsound = [(k, j) for k, (rows, drain) in enumerate(zip(want, seq)) for j, (row, refused) in enumerate(zip(rows, drain))
               if any(row) and not refused]
    assert unsound == [], "the guard would suppress a block the drain appends"
    assert [[not v.kept for v in rows] for _refused, rows in got] == seq, "`kept` is the drain's own sequential answer (52f1ffb5 A2, A3)"
    # a block dropped for a no-card id alone names the kept block that holds it
    clashes = [(k, j, no_card, holder) for k, (_refused, rows) in enumerate(got) for j, v in enumerate(rows) for no_card, holder in v.no_card]
    assert clashes and all(holder < j and got[k][1][holder].kept and f"\nno-card: {no_card} " in cases[k][1][holder]
                           and f"\nno-card: {no_card} " in cases[k][1][j] for k, j, no_card, holder in clashes)
    flat =[w for row in want for w in row]
    assert any(o for o, _d in flat) and any(d for _o, d in flat) and not all(o or d for o, d in flat), (
        "control: the generated blocks hold every verdict")
    bad_tip = mod.CARDS_TITLE + "\nno-card: T900 One.\nno-card: T900 Two.\n"
    assert _bus_validator_against_tip(bad_tip, mod.PROJECT, cases[0][1], specs, mod.CARD_VALIDATOR_STRIPPED_ENV)[0] is True


def test_r7_a4_the_fixtures_own_spelling_of_the_cards_target_reads_the_fixture():
    """8214b669 A4 as 68123c08 A3 corrects it: the fixture is read (offline and on the clone route) for the one spelling that
    is its own file on every volume, the path it names; a case alias is refused by name
    (test_r8_a3_an_aliased_cards_target_is_refused_by_name). A name only an unknown alias could match (an 8.3 short name, a
    stream) or another file is refused as a path mismatch. A6 (advisory): a manifest that is not a mapping is a fixture
    error, not an AttributeError."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    upper = meta["path"].replace("cards.md", "CARDS.md")
    assert upper != meta["path"]
    mod.CARDS_TARGET = meta["path"]
    assert _bus_cards_on_record(mod, meta, "")[3] == meta["bus_committed_at"]
    fake_meta, bus = _fake_bus(meta)
    bus.tip_text = bus.pinned
    assert _bus_cards_on_record(mod, fake_meta, "clone", bus)[2] == bus.tip
    for other in (meta["path"].replace("cards.md", "CARDS~1.MD"), meta["path"] + "::$DATA", meta["path"].replace("cards.md", "legacy-cards.md")):
        mod.CARDS_TARGET = other
        with pytest.raises(AssertionError, match="fixture path"):
            _bus_cards_on_record(mod, meta, "")
    for bad in ([], "manifest", 7):
        with pytest.raises(AssertionError, match="fixture manifest"):
            _bus_cards_on_record(mod, bad, "")


# ---------- adversary pass 68123c08 (A1-A4, A8): the literal inputs, RED on 68123c08 ----------

def _refusal_of(call) -> AssertionError | None:
    """The AssertionError `call` raises, or None when it answers: the guard's refusal, to be asserted on by type and text."""
    try:
        call()
    except AssertionError as e:
        return e
    return None


def _r8_clone_codes(mod, project: Path, tip_text: str, members: tuple[str, ...] = ("mlv-app",)) -> list[str]:
    """The guard's codes for `project` on the clone route, against a bus tip whose cards file is `tip_text` and whose specs/ holds
    a `<member>.md` for each of `members`."""
    cards, keys = bus_card_keys(tip_text, mod._JS_WS_CHARS)
    on_bus = {card_id: {"keys": found, "first_in": None} for card_id, found in cards.items()}
    return [p.split(" ")[0] for p in tracked_card_id_problems(mod, project, "HEAD", on_bus, keys, retired={}, snapshot_ct=None,
                                                              tip_text=tip_text, spec_files=[f"specs/{m}.md" for m in members])]


def _r8_tip(mod, *ids: str, rows: str = "") -> str:
    """A cards file the bus validator accepts: the title, a valid card for each id, then `rows`."""
    return mod.CARDS_TITLE + "".join(_r6_valid_cards(f"\n## {mod.PROJECT}/{i}\nrule: On the bus.\n") for i in ids) + rows


def test_r8_a1_a_block_is_judged_against_the_tip_alone_never_against_blocks_the_drain_may_not_keep(tmp_path):
    """68123c08 A1: the tip holds sol-bus-dup. A has `applies: peer` (a member of the tip's roster) and T101; B has T101
    and T102; C is an edited sol-bus-dup with T102; each block ends with a valid card. The drain keeps A, drops B for T101 and
    refuses C for its duplicate card id alone, so C is CARD_ID_ALREADY_ON_BUS. A replay that drops A for the roster keeps B and
    then loses C to B's T102; so C is named against the tip alone, with the peer on the roster or off it (52f1ffb5 A3)."""
    project, cfg, mod = _r4_project(tmp_path, "r8a1")
    box, p = cfg["outbox_dir"], mod.PROJECT
    commit(project, {
        f"{box}/20261214-sol-a.md": _r7_item(mod, f"## {p}/sol-a\nrule: A.\napplies: peer\nno-card: T101 A explains.\n## {p}/sol-a-end\nrule: A.\n"),
        f"{box}/20261215-sol-b.md": _r7_item(mod, f"## {p}/sol-b\nrule: B.\nno-card: T101 B explains.\nno-card: T102 B explains.\n"
                                                  f"## {p}/sol-b-end\nrule: B.\n"),
        f"{box}/20261216-sol-c.md": _r7_item(mod, f"## {p}/sol-bus-dup\nrule: Edited.\nno-card: T102 C explains.\n## {p}/sol-c-end\nrule: C.\n"),
    }, "three\n")
    for members in ((p, "peer"), (p,)):
        assert (members, _r8_clone_codes(mod, project, _r8_tip(mod, "sol-bus-dup"), members=members)) == (members, ["CARD_ID_ALREADY_ON_BUS"])


@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
def test_r8_a2_a_tip_the_bus_validator_already_refuses_judges_no_card(tmp_path):
    """68123c08 A2: the tip holds sol-bus-dup and two `no-card: T900` rows, and an edited sol-bus-dup is offered. The drain's
    invalid_cards refuses the whole set CARD_INVALID_UNATTRIBUTED before it judges a card, so the guard raises instead of
    naming a duplicate. Controls: with one T900 row it is named; with nothing to append the drain never validates the tip."""
    project, cfg, mod = _r4_project(tmp_path, "r8a2")
    path = f"{cfg['outbox_dir']}/20261216-sol-c.md"
    commit(project, {path: _r7_item(mod, f"## {mod.PROJECT}/sol-bus-dup\nrule: Edited.\n")}, "C\n")
    bad_tip = _r8_tip(mod, "sol-bus-dup", rows="\nno-card: T900 One.\nno-card: T900 Two.\n")
    refusal = _refusal_of(lambda: _r8_clone_codes(mod, project, bad_tip))
    assert type(refusal) is AssertionError and "the bus validator already refuses the tip" in str(refusal)
    assert _r8_clone_codes(mod, project, _r8_tip(mod, "sol-bus-dup", rows="\nno-card: T900 One.\n")) == ["CARD_ID_ALREADY_ON_BUS"]
    [it] = [i for i in mod.load_outbox_items(project, "HEAD") if i["path"] == path]
    key, _block = mod.render_block(it["item"], it["source_commit"], mod.PROJECT)
    assert _r8_clone_codes(mod, project, bad_tip + f"\nno-card: T901 outbox:{key}\n") == []


def test_r8_a3_an_aliased_cards_target_is_refused_by_name():
    """68123c08 A3: a case-sensitive bus holds cards.md and CARDS.md as two files, and only CARDS.md has sol-case; the live
    cards_target is specs/mlv-app/CARDS.md. The fixture answers for cards.md, so reading it would pass a card the drain
    refuses. Whether an alias is the fixture's file is the volume's to say, so each one (case, separator, trailing dot) is a
    named refusal, offline and on the clone route, never an acceptance."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    meta = load_bus_card_ids_fixture()
    fake_meta, bus = _fake_bus(meta)
    bus.tip_text = bus.pinned
    for alias in (meta["path"].replace("cards.md", "CARDS.md"), meta["path"].replace("/", "\\"), meta["path"] + ".", "./" + meta["path"]):
        mod.CARDS_TARGET = alias
        for route in (lambda: _bus_cards_on_record(mod, meta, ""), lambda: _bus_cards_on_record(mod, fake_meta, "clone", bus)):
            refusal = _refusal_of(route)
            assert (alias, type(refusal)) == (alias, AssertionError)
            assert "differs from the fixture's only as an alias" in str(refusal) and repr(alias) in str(refusal)


def test_r8_a4_a_tip_without_the_card_validator_judges_no_card():
    """68123c08 A4: a full clone whose tip contains the snapshot but holds no tools/validate-cards.mjs. The drain's r14_gate
    refuses every card there (CARD_VALIDATOR_ABSENT) before any append, so the clone reader raises instead of answering for
    the vendored validator. Control: the same tip with the validator reads. The read is the drain's own
    (card_validator_on_bus: `cat-file -e <tip>:tools/validate-cards.mjs`)."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text = bus.pinned
    assert _bus_cards_on_record(mod, fake_meta, "clone", bus)[2] == bus.tip
    bus.tip_validator = None
    refusal = _refusal_of(lambda: _bus_cards_on_record(mod, fake_meta, "clone", bus))
    assert type(refusal) is AssertionError
    assert "CARD_VALIDATOR_ABSENT" in str(refusal) and mod.CARD_VALIDATOR_REL in str(refusal)


def test_r8b_a1_a_tip_whose_card_validator_is_not_the_vendored_one_judges_no_card():
    """52f1ffb5 A1: the tip's validate-cards.mjs has MAX_CARD_LINES = 16. An edited, already-published card of 16 lines is
    refused by the vendored validator on its own rows, so the guard would drop it, while the drain (which runs the tip's own
    validator) refuses it for its duplicate id alone. The vendored verdict is only the drain's when the two files are the same,
    so the clone reader refuses a tip whose validator differs. Control: a tip holding the vendored file reads."""
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text = bus.pinned
    vendored = VALIDATE_CARDS_MJS.read_text(encoding="utf-8")
    bus.tip_validator = vendored.replace("MAX_CARD_LINES = 15", "MAX_CARD_LINES = 16")
    assert bus.tip_validator != vendored
    refusal = _refusal_of(lambda: _bus_cards_on_record(mod, fake_meta, "clone", bus))
    assert type(refusal) is AssertionError
    assert "is not the vendored" in str(refusal) and mod.CARD_VALIDATOR_REL in str(refusal)
    bus.tip_validator = vendored
    assert _bus_cards_on_record(mod, fake_meta, "clone", bus)[2] == bus.tip


def test_r8b_a4_a_tip_that_is_valid_once_a_block_is_appended_judges_its_cards(tmp_path):
    """52f1ffb5 A4: the tip ends `no-card: T101 Existing.` CR, with no LF. Read alone that row is malformed, but the drain
    validates the composed file first: its separator completes the CRLF, the whole file passes and the card is appended. So
    the guard answers for a new id instead of raising. Control: with an id the tip holds the composed file fails too, and the
    drain falls back to the tip alone (CARD_INVALID_UNATTRIBUTED), so the guard raises."""
    project, cfg, mod = _r4_project(tmp_path, "r8ba4")
    commit(project, {f"{cfg['outbox_dir']}/20261216-sol-new.md": _r7_item(mod, f"## {mod.PROJECT}/sol-new\nrule: New.\n")}, "new\n")
    cr_row = "\nno-card: T101 Existing.\r"
    refusal = _refusal_of(lambda: _r8_clone_codes(mod, project, _r8_tip(mod, "sol-new", rows=cr_row)))
    assert refusal is None if shutil.which("node") is None else "the bus validator already refuses the tip" in str(refusal)
    assert _r8_clone_codes(mod, project, _r8_tip(mod, "sol-other", rows=cr_row)) == []


def test_r8_a8_a_block_refused_for_an_id_it_names_seeds_no_outbox_duplicate(tmp_path):
    """68123c08 A8: the tip holds sol-existing. A offers an edited sol-existing plus sol-shared; B offers another sol-shared. The
    drain drops A for the tip duplicate and appends B, so A is CARD_ID_ALREADY_ON_BUS and B is no duplicate. Sibling: A holding
    sol-twice twice plus sol-shared is refused on its own rows, so it is named for sol-twice alone. Control: an A with neither
    makes the sol-shared pair the duplicate."""
    p = "mlv-app"
    first = {"tip": f"## {p}/sol-existing\nrule: Edited.\n", "own": f"## {p}/sol-twice\nrule: One.\n## {p}/sol-twice\nrule: Two.\n",
             "control": f"## {p}/sol-new\nrule: New.\n"}
    want = {"tip": [f"CARD_ID_ALREADY_ON_BUS [{p}/sol-existing]"],
            "own": [f"DUPLICATE_CARD_ID_IN_OUTBOX [{p}/sol-twice]"],
            "control": [f"DUPLICATE_CARD_ID_IN_OUTBOX [{p}/sol-shared]"]}
    for name, body in first.items():
        project, cfg, mod = _r4_project(tmp_path, f"r8a8-{name}")
        assert mod.PROJECT == p
        commit(project, {f"{cfg['outbox_dir']}/20261215-sol-a.md": _r7_item(mod, f"{body}## {p}/sol-shared\nrule: A.\n"),
                         f"{cfg['outbox_dir']}/20261216-sol-b.md": _r7_item(mod, f"## {p}/sol-shared\nrule: B.\n")}, "both\n")
        tip_text = _r8_tip(mod, "sol-existing")
        on_bus = {f"{p}/sol-existing": {"keys": [], "first_in": None}}
        problems = tracked_card_id_problems(mod, project, "HEAD", on_bus, set(), retired={}, snapshot_ct=None, tip_text=tip_text,
                                            spec_files=["specs/mlv-app.md"])
        assert (name, [" ".join(x.split(" ")[:2]) for x in problems]) == (name, want[name])


# ---------- adversary pass 52f1ffb5 (A2, A3, A5, A6) and 68123c08 A7: the literal inputs, RED on 4fc2ec06 ----------

def test_r9_a2_a_block_the_drain_drops_seeds_no_outbox_duplicate(tmp_path):
    """52f1ffb5 A2: a title-only tip. A carries sol-seed, no-card T101 and sol-a-end; B sol-shared, no-card T101 and sol-b-end; C
    sol-shared with another rule. The drain keeps A and C and drops B for T101, so B and C are no duplicate pair. What it does
    refuse is named instead: B's T101, which A holds (where A is already sent, B is kept and C is the duplicate, so the guard
    never passes this set). Without node the T101 clash is unseen and the pair is named (fail closed). Control: an A without
    T101 leaves B kept, and C is the duplicate."""
    node = shutil.which("node") is not None
    for name, a_row, want in (("literal", "no-card: T101 A explains.\n", ["DUPLICATE_NO_CARD_IN_OUTBOX"] if node else ["DUPLICATE_CARD_ID_IN_OUTBOX"]),
                              ("control", "no-card: T102 A explains.\n", ["DUPLICATE_CARD_ID_IN_OUTBOX"])):
        project, cfg, mod = _r4_project(tmp_path, f"r9a2-{name}")
        box, p = cfg["outbox_dir"], mod.PROJECT
        commit(project, {
            f"{box}/20261214-sol-a.md": _r7_item(mod, f"## {p}/sol-seed\nrule: A.\n{a_row}## {p}/sol-a-end\nrule: A.\n"),
            f"{box}/20261215-sol-b.md": _r7_item(mod, f"## {p}/sol-shared\nrule: B.\nno-card: T101 B explains.\n## {p}/sol-b-end\nrule: B.\n"),
            f"{box}/20261216-sol-c.md": _r7_item(mod, f"## {p}/sol-shared\nrule: C.\n"),
        }, "three\n")
        assert (name, _r8_clone_codes(mod, project, _r8_tip(mod))) == (name, want)


def test_r9_a2_a_block_named_as_an_outbox_duplicate_supplies_no_other_id(tmp_path):
    """52f1ffb5 A2, the same loop: A carries sol-one; B sol-one and sol-two; C sol-two. The drain keeps A, drops B for sol-one and
    keeps C, so the one duplicate is sol-one (A and B), on the clone route and offline."""
    project, cfg, mod = _r4_project(tmp_path, "r9a2b")
    box, p = cfg["outbox_dir"], mod.PROJECT
    commit(project, {f"{box}/20261214-sol-a.md": _r7_item(mod, f"## {p}/sol-one\nrule: A.\n"),
                     f"{box}/20261215-sol-b.md": _r7_item(mod, f"## {p}/sol-one\nrule: B.\n## {p}/sol-two\nrule: B.\n"),
                     f"{box}/20261216-sol-c.md": _r7_item(mod, f"## {p}/sol-two\nrule: C.\n")}, "three\n")
    assert _r8_clone_codes(mod, project, _r8_tip(mod)) == ["DUPLICATE_CARD_ID_IN_OUTBOX"]
    [problem] = tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired={}, snapshot_ct=None)
    assert problem.startswith(f"DUPLICATE_CARD_ID_IN_OUTBOX [{p}/sol-one] ")


@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
def test_r9_a3_a_tip_invalid_only_for_a_member_its_roster_lacks_judges_no_card(tmp_path):
    """52f1ffb5 A3: the tip holds sol-existing with `applies: retired-peer` and no specs/retired-peer.md; an edited sol-existing is
    offered. The drain refuses the invalid tip (CARD_INVALID_UNATTRIBUTED), so the guard raises. Controls: with the peer on the
    roster the duplicate is named; a tip whose roster lacks the project itself is refused as the drain refuses it."""
    project, cfg, mod = _r4_project(tmp_path, "r9a3")
    commit(project, {f"{cfg['outbox_dir']}/20261216-sol-c.md": _r7_item(mod, f"## {mod.PROJECT}/sol-existing\nrule: Edited.\n")}, "C\n")
    tip = mod.CARDS_TITLE + _r6_valid_cards(f"\n## {mod.PROJECT}/sol-existing\nrule: On the bus.\napplies: retired-peer\n")
    for members in ((mod.PROJECT,), ("retired-peer",)):
        refusal = _refusal_of(lambda members=members: _r8_clone_codes(mod, project, tip, members=members))
        assert (members, type(refusal)) == (members, AssertionError)
        assert "the bus validator already refuses the tip" in str(refusal)
    assert _r8_clone_codes(mod, project, tip, members=(mod.PROJECT, "retired-peer")) == ["CARD_ID_ALREADY_ON_BUS"]


@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
def test_r9_a3_a_block_the_roster_refuses_seeds_no_outbox_duplicate(tmp_path):
    """52f1ffb5 A3, the other place the roster decides: A carries sol-shared with `applies: retired-peer`, B another sol-shared. The
    drain refuses A for the roster and appends B: no duplicate. Control: with the peer on the roster A is kept and B is one."""
    project, cfg, mod = _r4_project(tmp_path, "r9a3b")
    box, p = cfg["outbox_dir"], mod.PROJECT
    commit(project, {f"{box}/20261215-sol-a.md": _r7_item(mod, f"## {p}/sol-shared\nrule: A.\napplies: retired-peer\n"),
                     f"{box}/20261216-sol-b.md": _r7_item(mod, f"## {p}/sol-shared\nrule: B.\n")}, "both\n")
    assert _r8_clone_codes(mod, project, _r8_tip(mod)) == []
    assert _r8_clone_codes(mod, project, _r8_tip(mod), members=(p, "retired-peer")) == ["DUPLICATE_CARD_ID_IN_OUTBOX"]


def test_r9_a3_the_roster_is_the_files_under_specs_at_the_tip_read_by_the_tips_own_rule(tmp_path):
    """52f1ffb5 A3: _bus_spec_files lists the files directly under specs/ at the tip (a directory is none, a nested file is none), as
    the validator's busMembers lists its checkout; a link there, or a tip with no specs/, is refused. The rule that reads
    members out of that listing is tools/fleet-membership.mjs, so a tip whose copy is absent or not the vendored one is refused by
    the clone reader, as a changed validator is."""
    real = _real_bus_with(tmp_path)
    empty = git(real, "rev-parse", "HEAD")
    tip = commit(real, {"specs/mlv-app.md": "m\n", "specs/peer.md": "p\n", "specs/mlv-app/cards.md": "# c\n", "specs/deep/x.md": "x\n",
                        "other/y.md": "y\n"}, "specs\n")
    assert _bus_spec_files(str(real), tip) == ["specs/mlv-app.md", "specs/peer.md"]
    blob = git(real, "rev-parse", f"{tip}:specs/peer.md")
    git(real, "update-index", "--add", "--cacheinfo", f"120000,{blob},specs/linked.md")
    git(real, "commit", "-q", "-m", "link")
    for sha, text in ((git(real, "rev-parse", "HEAD"), "are links"), (empty, "does not read")):
        refusal = _refusal_of(lambda sha=sha: _bus_spec_files(str(real), sha))
        assert (text, type(refusal)) == (text, AssertionError) and text in str(refusal)
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    bus.tip_text = bus.pinned
    vendored = FLEET_MEMBERSHIP_MJS.read_text(encoding="utf-8")
    for other in (None, vendored.replace("fleet-", "roster-")):
        bus.tip_membership = other
        refusal = _refusal_of(lambda: _bus_cards_on_record(mod, fake_meta, "clone", bus))
        assert type(refusal) is AssertionError and "is not the vendored fleet-membership.mjs" in str(refusal)
    bus.tip_membership = vendored
    assert _bus_cards_on_record(mod, fake_meta, "clone", bus)[2] == bus.tip


def test_r9_a5_a_version_whose_pin_files_are_absent_was_never_published(tmp_path):
    """52f1ffb5 A5: at S+1 the config sets tool_pin doctrine-outbox, the tree holds neither factory-pins file, and the card is filed
    `Old.`; at S+2 the pin is gone (tool_rel was valid all along) and the rule is New. The drain's preflight answers
    TOOL_ABSENT_AT_REF at S+1, so that version published nothing: clean. Control: with the pin runner and a pins file naming
    the tool at S+1 it may have: CARD_FRESHNESS_UNKNOWN."""
    for name, want in (("absent", []), ("control", ["CARD_FRESHNESS_UNKNOWN"])):
        project, cfg, mod = _r4_project(tmp_path, f"r9a5-{name}")
        path = f"{cfg['outbox_dir']}/20261216-sol-probe.md"
        pins = {mod.PIN_RUNNER_REL: "# runner\n", mod.PINS_REL: json.dumps({"tools": {"doctrine-outbox": {}}})} if name == "control" else {}
        commit(project, {"doctrine-outbox.config.json": json.dumps({**cfg, "tool_pin": "doctrine-outbox"}), path: _r5b_card(mod, "Old."), **pins},
               "S+1\n", env=_at(R4_SNAPSHOT + 1))
        commit(project, {"doctrine-outbox.config.json": json.dumps(cfg), path: _r5b_card(mod, "New.")}, "S+2\n", env=_at(R4_SNAPSHOT + 2))
        assert (name, _r4_codes(load_tool(project / "doctrine-outbox.config.json"), project)) == (name, want)


def test_r9_a5_the_pin_check_answers_as_the_drains_preflight_on_every_pins_file(tmp_path):
    """52f1ffb5 A5, differential against the drain: the pin runner present or absent, times each shape of pins file (absent, not
    JSON, not a mapping, no tools, tools not a mapping, another tool, this tool, this tool behind a BOM). _tool_may_run_at
    answers True exactly when the drain's own preflight gets past the pin. A pins blob the tree names but that does not read is
    a read failure (GitError), never absence."""
    project, _cfg, mod = _r4_project(tmp_path, "r9a5d")
    mod.TOOL_PIN = "doctrine-outbox"
    named = json.dumps({"tools": {"doctrine-outbox": {}}})
    shapes = [None, "not json", "[]", "{}", json.dumps({"tools": ["doctrine-outbox"]}), json.dumps({"tools": {"other": {}}}), named, "\ufeff" + named]
    seen = {True: 0, False: 0}
    for runner in (False, True):
        for text in shapes:
            files = {"notes.txt": f"{runner} {text!r}\n", **({mod.PIN_RUNNER_REL: "# runner\n"} if runner else {}), **({mod.PINS_REL: text} if text is not None else {})}
            git(project, "rm", "-r", "-q", "--ignore-unmatch", "factory-pins")
            head = commit(project, files, f"{runner} {text}\n")
            try:
                mod.require_tool_at_ref(project, head)
                drain_runs = True
            except mod.Unknown:
                drain_runs = False
            seen[drain_runs] += 1
            assert (runner, text, _tool_may_run_at(mod, project, head)) == (runner, text, drain_runs)
    assert seen == {True: 2, False: 14}, "control: both answers are held"
    blob = git(project, "rev-parse", f"{head}:{mod.PINS_REL}")
    obj = project / ".git" / "objects" / blob[:2] / blob[2:]
    obj.chmod(0o644)
    obj.unlink()
    with pytest.raises(mod.GitError):
        _tool_may_run_at(mod, project, head)


def test_r9_a6_a_listed_retirement_whose_card_the_bus_later_removed_stays_valid(tmp_path):
    """52f1ffb5 A6: the exercise-3 retirement with its shipped claim b9a45a74, and a descendant bus tip that removed the card and
    its rows. The drain verifies the claim at the claimed commit and appends nothing, and the clone's history still says which
    commit first added the card, so the guard is clean. Controls: a listed claim naming another commit is still refused, and so
    is an id the bus history never held."""
    project, cfg, mod = _r4_project(tmp_path, "r9a6")
    fake_meta, bus = _fake_bus(load_bus_card_ids_fixture())
    keys = fake_meta["cards"][EX3]["keys"]
    bus.tip_text = bus.pinned.replace(f"## {EX3}\n" + "".join(f"- **Outbox:** outbox:{k} mlv-app:0\n" for k in keys), "")
    on_bus, bus_keys, _tip, snapshot_ct = _bus_cards_on_record(mod, fake_meta, "clone", bus)
    assert EX3 not in on_bus and snapshot_ct is None
    path = f"{cfg['outbox_dir']}/20261017-exercise.md"
    for card_id, claim, want in ((EX3, "b9a45a7421924ae1557e03067abc82c8de217f91", []),
                                 (EX3, "918e8e40316c84b47b77464e322927f824c12d7e", ["PUBLISHED_AS_NOT_THE_PUBLISHING_COMMIT"]),
                                 (f"{mod.PROJECT}/sol-never", "b9a45a7421924ae1557e03067abc82c8de217f91", ["PUBLISHED_AS_ID_NOT_ON_BUS"])):
        item = _r7_item(mod, f"## {card_id}\nrule: Edited.\n").replace("law4: attested\n", f"law4: attested\npublished_as: {claim}\n")
        commit(project, {path: item}, "claim\n")
        problems = tracked_card_id_problems(mod, project, "HEAD", on_bus, bus_keys, retired={path: (claim, (card_id,))}, snapshot_ct=None)
        assert (card_id, claim, [x.split(" ")[0] for x in problems]) == (card_id, claim, want)


def test_r9_a7_one_row_holding_a_key_twice_lists_it_once():
    """68123c08 A7: a card row naming the same outbox key twice is one key, as a second row naming it is."""
    key = "d210bb12bedccd54"
    cards, keys = bus_card_keys(f"## mlv-app/a\n- **Outbox:** outbox:{key} and outbox:{key}\n- outbox:{key}\n", " ")
    assert cards == {"mlv-app/a": [key]} and keys == {key}


# ---------- review keys r10 on 28c99da7 (sol, fable): the literal inputs, RED on 28c99da7 ----------

@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
@pytest.mark.parametrize("lead", [" ", "\t", "\xa0", "\ufeff"])
def test_r11_b1_the_clone_roster_is_read_over_bare_names_as_the_drains_validator_reads_it(tmp_path, lead):
    """Sol and Fable r10 B1: specs/ holds mlv-app.md and `<lead>peer-app.md`. busMembers hands fleetMembers bare names, whose
    trim drops the lead, so peer-app is a member; a full path keeps it inside the string. A (applies: peer-app) and B share an
    id, so the drain appends A and refuses B: the guard names the pair. Control: with no such file, A is dropped."""
    project, cfg, mod = _r4_project(tmp_path, "r11b1")
    box, p = cfg["outbox_dir"], mod.PROJECT
    commit(project, {f"{box}/20261215-sol-a.md": _r7_item(mod, f"## {p}/sol-probe\nrule: A.\napplies: peer-app\n"),
                     f"{box}/20261216-sol-b.md": _r7_item(mod, f"## {p}/sol-probe\nrule: B.\n")}, "both\n")
    for specs, want in (([f"specs/{p}.md", f"specs/{lead}peer-app.md"], ["DUPLICATE_CARD_ID_IN_OUTBOX"]),
                        ([f"specs/{p}.md"], [])):
        got = tracked_card_id_problems(mod, project, "HEAD", {}, set(), retired={}, snapshot_ct=None, tip_text=_r8_tip(mod),
                                       spec_files=specs)
        assert (specs, [x.split(" ")[0] for x in got]) == (specs, want)


@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
def test_r11_b2_a_crlf_tip_ending_in_a_lone_cr_is_refused_as_the_drains_append_leaves_it(tmp_path):
    """Sol r10 B2 (Fable A2): a CRLF tip whose last row is `no-card: T101 Existing.` CR. The drain's append_block_to_file sees
    CRLF, so it leaves CR CR LF after that row and the validator refuses the file, then the tip: CARD_INVALID_UNATTRIBUTED.
    The guard composes the same bytes, so it raises."""
    project, cfg, mod = _r4_project(tmp_path, "r11b2")
    commit(project, {f"{cfg['outbox_dir']}/20261216-sol-new.md": _r7_item(mod, f"## {mod.PROJECT}/sol-new\nrule: New.\n")}, "new\n")
    tip = "# Cards\r\n\r\nno-card: T101 Existing.\r"
    refusal = _refusal_of(lambda: _r8_clone_codes(mod, project, tip))
    assert "the bus validator already refuses the tip" in str(refusal)
    assert _r8_clone_codes(mod, project, tip + "\n") == [], "control: a whole CRLF tip is judged and takes the card"


def test_r11_b2_the_guard_reads_the_tips_cards_file_with_the_line_endings_git_holds(tmp_path):
    """Sol r10 B2: the reader hands the composition the blob's own endings; every other read stays LF."""
    real = _real_bus_with(tmp_path)
    text = "# Cards\r\n\r\nno-card: T101 Existing.\r"
    tip = commit(real, {"specs/mlv-app/cards.md": text}, "cards\n")
    assert _bus_tip_cards_text(str(real), tip, "specs/mlv-app/cards.md") == text
    assert _bus_tip_cards_text(str(real), tip, "specs/mlv-app/absent.md") is None


@pytest.mark.parametrize("name", ["literal-pair", "roster-first", "no-card-fallback", "within-one-block"])
@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
def test_r11_b4_a_block_the_roster_refuses_raises_no_outbox_duplicate(tmp_path, name):
    """Sol r10 B4 (Fable A4): a block whose `applies` names a non-member can never append, so it is no half of a duplicate
    pair, whichever of the two comes first, and it draws no DUPLICATE_NO_CARD_IN_OUTBOX. Control: two cards of one such
    block sharing an id are still named."""
    project, cfg, mod = _r4_project(tmp_path, f"r11b4-{name}")
    p = mod.PROJECT
    absent = "applies: absent-peer\n"
    bodies, want = {
        "literal-pair": ([f"## {p}/shared\nrule: A.\n", f"## {p}/shared\nrule: B.\n{absent}"], []),
        "roster-first": ([f"## {p}/shared\nrule: A.\n{absent}", f"## {p}/shared\nrule: B.\n"], []),
        "no-card-fallback": ([f"## {p}/a\nrule: A.\nno-card: T101 A explains.\n## {p}/a-end\nrule: A.\n",
                              f"## {p}/shared\nrule: B.\nno-card: T101 B explains.\n## {p}/b-end\nrule: B.\n",
                              f"## {p}/shared\nrule: C.\n{absent}"], []),
        "within-one-block": ([f"## {p}/twice\nrule: A.\n{absent}## {p}/twice\nrule: B.\n"], ["DUPLICATE_CARD_ID_IN_OUTBOX"]),
    }[name]
    commit(project, {f"{cfg['outbox_dir']}/202612{15 + i}-sol-{i}.md": _r7_item(mod, body) for i, body in enumerate(bodies)}, "items\n")
    assert _r8_clone_codes(mod, project, _r8_tip(mod)) == want


def _refreshed_past_a_removal(card_id: str) -> dict:
    """The fixture as a refresh writes it after the bus removed `card_id`: its card gone, its first addition kept."""
    meta = load_bus_card_ids_fixture()
    cards = {k: v for k, v in meta["cards"].items() if k != card_id}
    return {**meta, "cards": cards, "removed_cards": {card_id: meta["cards"][card_id]["first_in"]}}


def test_r11_b3_a_listed_retirement_survives_a_fixture_refresh_that_dropped_its_card(tmp_path, monkeypatch):
    """Sol r10 B3 (Fable A3): the bus removes exercise-3 and the fixture is refreshed past that. The claim is about history, so
    the fixture carries the first addition in `removed_cards` and the offline guard, the clone route and the backfill
    companion still pass the listed retirement. Controls: another claim is refused; on the clone route a removed entry that
    is still on the bus, or names another first addition, is refused; so is a malformed `removed_cards`."""
    import test_doctrine_outbox as companion
    meta = _refreshed_past_a_removal(EX3)
    project, cfg, mod = _r4_project(tmp_path, "r11b3")
    path = f"{cfg['outbox_dir']}/20261017-exercise.md"
    on_bus, bus_keys, _tip, snapshot_ct = _bus_cards_on_record(mod, meta, "")
    for claim, want in (("b9a45a7421924ae1557e03067abc82c8de217f91", []),
                        ("918e8e40316c84b47b77464e322927f824c12d7e", ["PUBLISHED_AS_NOT_THE_PUBLISHING_COMMIT"])):
        item = _r7_item(mod, f"## {EX3}\nrule: Edited.\n").replace("law4: attested\n", f"law4: attested\npublished_as: {claim}\n")
        commit(project, {path: item}, "claim\n")
        got = tracked_card_id_problems(mod, project, "HEAD", on_bus, bus_keys, retired={path: (claim, (EX3,))}, snapshot_ct=snapshot_ct)
        assert (claim, [x.split(" ")[0] for x in got]) == (claim, want)

    fake_meta, bus = _fake_bus(meta)
    bus.tip_text, gone = bus.pinned, meta["removed_cards"][EX3]
    bus.history += f"commit {gone}\n+## {EX3}\n"
    assert _bus_cards_on_record(mod, fake_meta, "clone", bus)[0].first_added[EX3] == gone
    for bad in ({EX3: "a" * 40}, {MF1: fake_meta["cards"][MF1]["first_in"]}):
        with pytest.raises(AssertionError, match="removed_cards"):
            _bus_cards_on_record(mod, {**fake_meta, "removed_cards": bad}, "clone", bus)
    for bad in ([], {EX3: "b9a45a74"}, {EX3: None}, {"not a card": "a" * 40}, {MF1: "a" * 40}):
        with pytest.raises(AssertionError, match="removed_cards"):
            _bus_cards_on_record(mod, {**meta, "removed_cards": bad}, "")

    monkeypatch.setattr(sys.modules[__name__], "load_bus_card_ids_fixture", lambda raw=None: meta)
    companion.test_shipped_backfill_items_all_validate_and_screen_clean()


def test_r11_h1_a_clone_read_is_bounded_and_a_timeout_is_never_an_unread_answer(monkeypatch):
    """Sol r10 hardening: every git read of the bus clone carries the tool's 120 s bound, and passing it raises. A timeout read
    as None would be absence to the callers that probe with one (symbolic-ref, cat-file -e). The read's duration is swept
    across the bound."""
    def fake_run(cmd, **kw):
        bound = kw.get("timeout")
        if bound is not None and took > bound:
            raise subprocess.TimeoutExpired(cmd, bound)
        return subprocess.CompletedProcess(cmd, 0, b"ok\n", b"")

    monkeypatch.setattr(subprocess, "run", fake_run)
    for took in [*range(0, 241, 5), 119.999, 120.001, 10 ** 9]:
        try:
            answer = _bus_git("clone", "config", "--list", "-z")
        except subprocess.TimeoutExpired:
            answer = "raised"
        assert (took, answer) == (took, "ok\n" if took <= 120 else "raised")


@pytest.mark.skipif(shutil.which("node") is None, reason="node is not on PATH")
def test_r11_the_tip_verdict_answers_as_the_drain_on_generated_line_endings_and_spec_names(tmp_path):
    """Sol r10 B1 and B2, differential against the drain itself: 16 generated bus tips (LF or CRLF, ending in a newline, none, a
    lone CR or CR LF after a no-card row; specs/ holding names with leading white space) and one to three rendered blocks.
    The oracle is the drain's own code on a checkout of that tip: append_block_to_file and validate_cards_file for the
    batch, then invalid_cards when it fails. _bus_validator_against_tip must report the same refused tip and keep the same
    blocks."""
    import random
    rng = random.Random(20261222)
    wt = _real_bus_with(tmp_path)
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    p, fields = mod.PROJECT, R6_CARD_FIELDS.rstrip("\n")
    for rel, vendored in ((mod.CARD_VALIDATOR_REL, VALIDATE_CARDS_MJS), (FLEET_MEMBERSHIP_REL, FLEET_MEMBERSHIP_MJS)):
        commit(wt, {rel: vendored.read_text(encoding="utf-8")}, f"{rel}\n")
    commit(wt, {"RULINGS.md": "# Rulings\n", **{f"specs/{name}.md": "spec\n" for name in (p, "peer-app", " lead-app", "\xa0nbsp-app")}}, "specs\n")
    seen: set[tuple] = set()
    for n in range(16):
        eol = rng.choice(["\n", "\r\n"])
        rows = ["# Cards", ""]
        if rng.random() < 0.6:
            rows += [f"## {p}/t{rng.randint(0, 2)}", "rule: t.", *fields.split("\n"), ""]
        rows.append(f"no-card: T{rng.randint(100, 102)} tip reason.")
        tip = eol.join(rows) + rng.choice([eol, "", "\r", "\r\n"])
        blocks = []
        for j in range(rng.randint(1, 3)):
            body = [f"## {p}/s{rng.randint(0, 1)}", "rule: s.", *fields.split("\n")]
            if rng.random() < 0.5:
                body.append(f"applies: {rng.choice(['peer-app', 'lead-app', 'nbsp-app', 'absent-app'])}")
            if rng.random() < 0.4:
                body += [f"no-card: T{rng.randint(100, 103)} block reason.", f"## {p}/end-{n}-{j}", "rule: s.", *fields.split("\n")]
            blocks.append(mod.render_block({"meta": {"target": mod.CARDS_TARGET}, "body": "\n".join(body) + "\n"}, "a" * 40, p)[1])
        head = commit(wt, {mod.CARDS_TARGET: tip, "case.txt": f"{n}\n"}, f"case {n}\n")
        path = wt / mod.CARDS_TARGET
        before = path.read_bytes()
        assert before == tip.encode("utf-8"), "control: the checkout holds the tip's own bytes"
        for block in blocks:
            mod.append_block_to_file(path, block)
        try:
            mod.validate_cards_file(wt)
            refused, kept = False, [True] * len(blocks)
        except mod.Refusal as e:
            assert e.code == "CARD_INVALID", e
            path.write_bytes(before)
            cards = [{"block": block, "index": i} for i, block in enumerate(blocks)]
            bad = mod.invalid_cards(wt, head, cards)
            refused = any(code == "CARD_INVALID_UNATTRIBUTED" for _c, code, _d in bad)
            dropped = {c["index"] for c, _code, _d in bad}
            kept = [i not in dropped for i in range(len(blocks))]
        path.write_bytes(before)
        got_refused, verdicts = _bus_validator_against_tip(tip, p, blocks, _bus_spec_files(str(wt), head), mod.CARD_VALIDATOR_STRIPPED_ENV)
        assert (n, repr(tip), got_refused) == (n, repr(tip), refused)
        if not refused:
            assert (n, repr(tip), [v.kept for v in verdicts]) == (n, repr(tip), kept)
        seen.add((eol, tip.endswith("\r"), refused, all(kept)))
    assert {s[2] for s in seen} == {True, False} and {s[3] for s in seen} == {True, False} and {s[0] for s in seen} == {"\n", "\r\n"}, seen
    assert any(s[0] == "\r\n" and s[1] and s[2] for s in seen), f"control: a refused CRLF tip ending in a lone CR is generated {seen}"
