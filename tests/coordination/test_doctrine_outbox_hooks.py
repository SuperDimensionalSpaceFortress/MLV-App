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
_HEX40_RE = re.compile(r"^[0-9a-f]{40}$")


def card_ids(text: str, ws: str) -> list[str]:
    """Every card id in `text` as the bus validator reads one: each LF row that opens `## `, its text[3:] trimmed with the JS
    whitespace set `ws` (the tool's _JS_WS_CHARS). Every row, not only the first: one item body can render two cards (A1, A3)."""
    return [row[3:].strip(ws) for row in text.replace("\r\n", "\n").split("\n") if row.startswith("## ")]


def bus_card_keys(cards_md: str, ws: str) -> tuple[dict[str, list[str]], set[str]]:
    """({card id: [every outbox key in its rows]}, every outbox key anywhere in the file): a card runs from its `## ` row to the
    next one, read as card_ids reads it."""
    cards: dict[str, list[str]] = {}
    current = None
    for row in cards_md.replace("\r\n", "\n").split("\n"):
        if row.startswith("## "):
            current = row[3:].strip(ws)
            cards.setdefault(current, [])
        elif current is not None:
            cards[current] += [k for k in _BUS_KEY_RE.findall(row) if k not in cards[current]]
    return cards, set(_BUS_KEY_RE.findall(cards_md))


def bus_keys_before_cards(cards_md: str) -> set[str]:
    """Every outbox key in the rows before the file's first `## ` row: the keys outside every card."""
    keys: set[str] = set()
    for row in cards_md.replace("\r\n", "\n").split("\n"):
        if row.startswith("## "):
            break
        keys |= set(_BUS_KEY_RE.findall(row))
    return keys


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


def _bus_git_env() -> dict[str, str]:
    """The environment for a git read of the bus clone: every inherited GIT_* variable dropped, so an inherited GIT_DIR,
    GIT_INDEX_FILE or GIT_TRACE* can neither redirect the read nor make it write a trace file (Sol r1 T-01), and
    GIT_NO_LAZY_FETCH=1 set, so a partial clone missing an object fails the read instead of fetching and storing it (A7)."""
    return {**{k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}, "GIT_NO_LAZY_FETCH": "1"}


def _bus_git(clone: str, *args: str) -> str | None:
    """stdout of one read-only git command in the bus clone (LF), or None when git fails: unread is never empty."""
    proc = subprocess.run(["git", "-C", clone, *args], capture_output=True, env=_bus_git_env())
    return proc.stdout.decode("utf-8").replace("\r\n", "\n") if proc.returncode == 0 else None


def bus_first_added(log_text: str, ws: str) -> dict[str, str]:
    """{card id: the commit whose diff first added a `## ` row reading as that id} from `git log --reverse --format=commit %H -p
    --unified=0` over the cards file: the oldest `+## ` row wins, read as card_ids reads a heading."""
    first: dict[str, str] = {}
    current = ""
    for row in log_text.split("\n"):
        if row.startswith("commit ") and _HEX40_RE.match(row[7:].strip()):
            current = row[7:].strip()
        elif row.startswith("+## ") and current:
            first.setdefault(row[4:].strip(ws), current)
    return first


def _bus_cards_on_record(mod, meta: dict | None = None, clone: str | None = None,
                         run_git=_bus_git) -> tuple[dict[str, dict], set[str], str, int | None]:
    """({card id: {"keys", "first_in"}}, every key on the bus, the bus tip read or "", the snapshot time or None) from the fixture.
    The manifest is checked whole (A6) and, read from disk, against its pinned digest (B3). With a bus clone (FACTORY_BUS_CLONE) its
    file at bus_sha must equal the fixture, bus_committed_at must be bus_sha's commit time, its tip must be readable (A4), every
    first_in is re-derived from the clone's own history of the file and must agree (B3), and the tip's cards are added with their
    derived first_in (B4). The snapshot time is None once a tip was read: the tip, not the snapshot, then says what is on the bus."""
    meta = meta if meta is not None else load_bus_card_ids_fixture()
    assert _HEX40_RE.match(meta.get("bus_sha") or "") and meta["bus_sha"][:8] in BUS_CARD_IDS_FIXTURE.name, "fixture bus_sha"
    assert meta.get("path") == mod.CARDS_TARGET, f"fixture path {meta.get('path')!r} is not {mod.CARDS_TARGET}"
    assert re.match(r"^[0-9a-f]{64}$", meta.get("sha256_lf") or ""), "fixture sha256_lf"
    assert type(meta.get("bus_committed_at")) is int and 0 < meta["bus_committed_at"] < 2 ** 32, "fixture bus_committed_at"
    key_ok = re.compile(r"^[0-9a-f]{16}$").match
    assert isinstance(meta.get("keys_outside_cards"), list) and all(
        isinstance(k, str) and key_ok(k) for k in meta["keys_outside_cards"]), "fixture keys_outside_cards"
    assert meta.get("cards") and all(_HEX40_RE.match(v.get("first_in") or "") and isinstance(v.get("keys"), list)
                                     and all(isinstance(k, str) and key_ok(k) for k in v["keys"])
                                     for v in meta["cards"].values()), "fixture cards"
    cards = {k: {"keys": list(v["keys"]), "first_in": v["first_in"]} for k, v in meta["cards"].items()}
    # every key in the file, as the drain's key_on_bus reads one: in a card's rows or outside every card (A11)
    all_keys = {k for v in cards.values() for k in v["keys"]} | set(meta["keys_outside_cards"])
    clone = os.environ.get("FACTORY_BUS_CLONE", "") if clone is None else clone
    if not clone:
        return cards, all_keys, "", meta["bus_committed_at"]
    # a partial (promisor) clone could fetch and store a missing object on any read below, and GIT_NO_LAZY_FETCH is unknown to a
    # git older than 2.44, so such a clone is refused before the first object read, whatever git runs (adversary 82669b17 A6)
    cfg = run_git(clone, "config", "--list")
    assert cfg is not None, f"FACTORY_BUS_CLONE={clone!r}: its git config does not read; unread is not a full clone"
    promisor = [row for row in cfg.lower().split("\n") if row.startswith("extensions.partialclone=")
                or re.match(r"^remote\..*\.(promisor=true|partialclonefilter=)", row)]
    assert not promisor, f"FACTORY_BUS_CLONE={clone!r} is a partial clone ({promisor}); use a full clone of the bus"
    pinned = run_git(clone, "show", f"{meta['bus_sha']}:{meta['path']}")
    assert pinned is not None, f"FACTORY_BUS_CLONE={clone!r} holds no {meta['path']} at {meta['bus_sha']}"
    assert hashlib.sha256(pinned.encode("utf-8")).hexdigest() == meta["sha256_lf"], "the fixture's sha256_lf is not the bus file's"
    pinned_cards, pinned_keys = bus_card_keys(pinned, mod._JS_WS_CHARS)
    assert pinned_cards == {k: v["keys"] for k, v in cards.items()}, f"{BUS_CARD_IDS_FIXTURE.name} does not match the bus at {meta['bus_sha']}"
    assert pinned_keys == all_keys, f"{BUS_CARD_IDS_FIXTURE.name} keys_outside_cards does not match the bus at {meta['bus_sha']}"
    # and each key where the fixture says it is: the keys before the first card are exactly keys_outside_cards (A9)
    assert bus_keys_before_cards(pinned) == set(meta["keys_outside_cards"]), (
        f"{BUS_CARD_IDS_FIXTURE.name} keys_outside_cards does not match the bus at {meta['bus_sha']} (keys before the first card)")
    ct = (run_git(clone, "show", "-s", "--format=%ct", meta["bus_sha"]) or "").strip()
    assert ct == str(meta["bus_committed_at"]), f"fixture bus_committed_at {meta['bus_committed_at']} is not {meta['bus_sha'][:8]}'s commit time {ct!r}"
    # origin/master when the clone HAS that ref, else master: a present ref that does not resolve fails, and never falls through
    # to an older local master (adversary 82669b17 A7)
    refs = run_git(clone, "for-each-ref", "--format=%(refname)", "refs/remotes/origin/master", "refs/heads/master")
    assert refs is not None, f"FACTORY_BUS_CLONE={clone!r}: its refs do not read; unread is not empty"
    present = refs.split()
    ref = next((r for r in ("refs/remotes/origin/master", "refs/heads/master") if r in present), "")
    assert ref, f"FACTORY_BUS_CLONE={clone!r}: neither origin/master nor master resolves; unread is not empty"
    tip = (run_git(clone, "rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}") or "").strip()
    assert _HEX40_RE.match(tip), f"FACTORY_BUS_CLONE={clone!r}: {ref} is present but does not resolve to a commit; unread is not empty"
    # the tip replaces the snapshot only when it is at least as new (A6)
    assert run_git(clone, "merge-base", "--is-ancestor", meta["bus_sha"], tip) is not None, (
        f"FACTORY_BUS_CLONE={clone!r}: its tip {tip[:12]} does not contain the fixture's {meta['bus_sha'][:12]}; fetch the clone")
    newer = run_git(clone, "show", f"{tip}:{meta['path']}")
    assert newer is not None, f"FACTORY_BUS_CLONE={clone!r}: the tip {tip[:12]} does not read {meta['path']}; unread is not empty"
    # a heading first written in a merge resolution is in the merge's diff against its first parent (A8); topo order, so a parent
    # is always read before its child
    history = run_git(clone, "log", "--reverse", "--topo-order", "--diff-merges=first-parent", "--format=commit %H", "-p",
                      "--unified=0", "--no-color", "--no-ext-diff", "--no-textconv", tip, "--", meta["path"])
    assert history is not None, f"FACTORY_BUS_CLONE={clone!r}: the history of {meta['path']} at {tip[:12]} does not read"
    derived = bus_first_added(history, mod._JS_WS_CHARS)
    wrong = {k: (v["first_in"], derived.get(k)) for k, v in cards.items() if derived.get(k) != v["first_in"]}
    assert not wrong, f"fixture first_in is not the commit that first added the card on the clone (fixture, clone): {wrong}"
    # the tip alone says what is on the bus now: a card or key the tip removed is not on it (A3)
    newer_cards, newer_keys = bus_card_keys(newer, mod._JS_WS_CHARS)
    tip_cards = {card_id: {"keys": keys, "first_in": cards[card_id]["first_in"] if card_id in cards else derived.get(card_id)}
                 for card_id, keys in newer_cards.items()}
    return tip_cards, newer_keys, tip, None


# One git grep's -e arguments stay under this many characters, far below the Windows command-line limit (32767), so any number of
# pending ids is read in batches instead of failing before git starts (adversary 82669b17 A8).
GREP_PATTERN_BUDGET = 8000


def _historical_card_key(mod, repo: Path, sha: str, path: str) -> tuple[str, list[str]] | None:
    """(the key the drain would have rendered, the card ids it would have appended) for the item at `path` as committed at `sha`;
    None when that version is not a cards item the drain would publish (it does not parse, or targets another file: A3). A
    version that does not READ is an assertion, never None: an unread blob cannot say the key held (A4)."""
    rc, text, err, lone_cr = mod.git_show_item_text(repo, f"{sha}:{path}")
    assert rc == 0, f"git show {sha[:12]}:{path} failed ({rc}: {err.strip()}): an unread version is not an unchanged key"
    try:
        item = mod.parse_item(text if text.endswith("\n") else text + "\n", lone_cr)
    except mod.Refusal:
        return None   # the drain refuses a version it cannot parse, so it never published that one
    if item["meta"]["target"] != mod.CARDS_TARGET:
        return None
    src = item["meta"]["source_commit"]
    if src == "PENDING":
        src = mod.added_in(repo, sha, path) or "PENDING"
    return mod.idempotency_key(src, item["meta"]["target"], item["body"]), card_ids(item["body"], mod._JS_WS_CHARS)


def _grep_batches(ids: list[str], budget: int = GREP_PATTERN_BUDGET) -> list[list[str]]:
    """`ids` cut into runs whose `-e <id>` arguments together stay within `budget` characters (one id per run at the least)."""
    batches: list[list[str]] = [[]]
    used = 0
    for card_id in ids:
        cost = len(card_id) + 4
        if batches[-1] and used + cost > budget:
            batches.append([])
            used = 0
        batches[-1].append(card_id)
        used += cost
    return [b for b in batches if b]


def _ids_rekeyed_since(mod, repo: Path, sha: str, pending: dict[str, str], since: int) -> dict[str, str]:
    """{card id: why} for each id in `pending` ({id: the key the drain renders for it now}) that some outbox cards item carried
    under a DIFFERENT key on the first-parent line of `sha` (the line the drain publishes from) after `since`: every first-parent
    commit touching the outbox whose commit time is after `since`, wherever it sits in the line (commit times need not fall
    along it: A2), and the newest one at or before it. Read by id, not by path, so an edit merged after the snapshot (its own
    commit dated earlier) and a card re-filed at a new path are both seen (A2). The grep is a fixed-string search for the bare
    id, so a heading the bus validator trims to that id (`##  id`, a trailing U+FEFF) is found too, and card_ids then reads each
    hit as the validator does (A1). An id whose key held throughout was, in every version the drain could have published since
    the snapshot, under the current key."""
    rows = [r.split() for r in mod.git(repo, "log", "--first-parent", "--format=%H %ct", sha, "--", mod.OUTBOX_DIR).splitlines() if r.strip()]
    window: list[str] = []
    newest_at_or_before = False
    for commit_sha, ct in rows:
        if int(ct) > since:
            window.append(commit_sha)
        elif not newest_at_or_before:
            window.append(commit_sha)
            newest_at_or_before = True
    stale: dict[str, str] = {}
    for commit_sha in window:
        hits: set[str] = set()
        for batch in _grep_batches(sorted(pending)):
            grep = ["grep", "-l", "-F"] + [a for card_id in batch for a in ("-e", card_id)] + [commit_sha, "--", mod.OUTBOX_DIR]
            rc, out, err = mod.git_try(repo, *grep)
            assert rc in (0, 1), f"git grep at {commit_sha[:12]}: {err}"
            hits |= {hit.split(":", 1)[1] if hit.startswith(commit_sha + ":") else hit for hit in out.splitlines() if hit}
        for path in sorted(hits):
            then = _historical_card_key(mod, repo, commit_sha, path)
            if then is None:
                continue
            key, ids = then
            for card_id in ids:
                if card_id in pending and key != pending[card_id] and card_id not in stale:
                    stale[card_id] = f"{path} at {commit_sha[:12]} carried it under key {key}, not {pending[card_id]}"
    return stale


def tracked_card_id_problems(mod, repo: Path, ref: str, on_bus: dict[str, dict], bus_keys: set[str], *,
                             retired: dict[str, tuple[str, tuple[str, ...]]], snapshot_ct: int | None,
                             clone: str = "", tip: str = "") -> list[str]:
    """Each committed cards item on `ref` the drain would refuse as a duplicate card id, named: an id two cards share (in two
    items or one), or an item with no `published_as` whose key is not on the bus while one of its ids is (the drain would append
    it again). A `published_as` is admitted only on an item `retired` lists with that exact claim and id list (B1), and must name
    the bus commit that first added EVERY id the item carries (first_in, fixture or clone-derived; A2, B3, B4); an unknown first_in
    is refused, never skipped. Offline (`snapshot_ct` set), an item whose ids the fixture lacks is FRESHNESS_UNKNOWN when any of
    them was carried under another key on the drain's first-parent line after the snapshot (B2, A2): the drain may have published
    that version since. What offline CANNOT see: a card written onto the bus by hand after the snapshot under an id a tracked,
    never-re-keyed item also carries, whenever that item was committed; FACTORY_BUS_CLONE sees it, and the drain's own validator
    refuses it before any push (pinned by test_a_card_hand_published_after_the_snapshot_is_the_clone_route_s_and_the_offline_limit_is_pinned).
    `ref` is resolved once, so every read is of one commit (A10). Unparseable items are other tests' business."""
    seen: dict[str, str] = {}
    problems: list[str] = []
    sha = mod.git(repo, "rev-parse", "--verify", f"{ref}^{{commit}}")
    # the answer is for the committed revision, so the config the tool was loaded from must be that revision's config: a
    # working-tree edit (say outbox_dir pointed at an empty directory) would otherwise read no items at all (adversary 82669b17 A5)
    # The module's LIVE configuration is compared, not the file on disk now, so a config restored after loading cannot pass, and
    # the committed bytes are read as the tool reads a config (utf-8-sig, so a BOM is admitted) (adversary df8c3bdc A4).
    rc, committed_cfg, err = mod.git_try(repo, "show", f"{sha}:{mod.CONFIG_NAME}")
    assert rc == 0, f"{mod.CONFIG_NAME} does not read at {sha[:12]}: {err}"
    spec = importlib.util.spec_from_file_location(f"doctrine_outbox_committed_{time.monotonic_ns()}", TOOL_SRC)
    committed = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(committed)
    committed.configure(json.loads(committed_cfg.encode("utf-8").decode("utf-8-sig")), mod.CONFIG_PATH)
    live = ("PROJECT", "OUTBOX_DIR", "SENT_DIR", "SENT_PREFIX", "CARDS_TARGET", "KERNEL_DIR", "TARGETS")
    assert all(getattr(mod, a) == getattr(committed, a) for a in live), (
        f"the tool is configured as {[getattr(mod, a) for a in live]}, not as the {mod.CONFIG_NAME} committed at {sha[:12]} "
        f"({[getattr(committed, a) for a in live]})")
    if snapshot_ct is not None:
        shallow = mod.git(repo, "rev-parse", "--is-shallow-repository")
        assert shallow == "false", f"{repo} is a shallow clone ({shallow!r}): an item's history is unknown, not unchanged"
    pending: dict[str, tuple[str, str]] = {}
    for it in mod.load_outbox_items(repo, sha):
        if "error" in it:
            continue
        item = it["item"]
        claim = item["meta"].get("published_as")
        if claim and item["meta"]["target"] != mod.CARDS_TARGET:
            # a claim on any target is a retirement too; RETIRED_CARDS lists cards only (A4)
            problems.append(f"PUBLISHED_AS_NOT_A_LISTED_RETIREMENT {it['path']} claims {claim} on {item['meta']['target']}: published_as "
                            f"is admitted only on an item RETIRED_CARDS lists")
        if item["meta"]["target"] != mod.CARDS_TARGET:
            continue
        ids = card_ids(item["body"], mod._JS_WS_CHARS)
        for card_id in ids:
            if card_id in seen:
                problems.append(f"DUPLICATE_CARD_ID_IN_OUTBOX [{card_id}] {seen[card_id]} and {it['path']}")
            seen.setdefault(card_id, it["path"])
        if claim:
            if retired.get(it["path"]) != (claim, tuple(ids)):
                problems.append(f"PUBLISHED_AS_NOT_A_LISTED_RETIREMENT {it['path']} claims {claim} for {ids}: published_as is admitted "
                                f"only on an item RETIRED_CARDS lists with that claim and those ids")
            for card_id in ids:
                first_in = on_bus.get(card_id, {}).get("first_in")
                if card_id not in on_bus:
                    problems.append(f"PUBLISHED_AS_ID_NOT_ON_BUS [{card_id}] {it['path']} (refresh {BUS_CARD_IDS_FIXTURE.name} if it is newer)")
                elif first_in is None:
                    problems.append(f"PUBLISHED_AS_FIRST_ADDITION_UNKNOWN [{card_id}] {it['path']}: no commit on the bus history adds it")
                elif claim != first_in:
                    problems.append(f"PUBLISHED_AS_NOT_THE_PUBLISHING_COMMIT [{card_id}] {it['path']} claims {claim}; the bus added it in {first_in}")
            if tip:
                why = mod.verify_published_as(Path(clone), tip, item)
                if why is not None:
                    problems.append(f"PUBLISHED_AS_UNVERIFIED {it['path']}: {why}")
            continue
        key, _block = mod.render_block(item, it["source_commit"], mod.PROJECT)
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
    inherited GIT_* variable reaches any git the guard runs, the tool's included (A5), and none of them lazy-fetches (A7)."""
    for name in [k for k in os.environ if k.upper().startswith("GIT_")]:
        monkeypatch.delenv(name)
    monkeypatch.setenv("GIT_NO_LAZY_FETCH", "1")
    mod = load_tool(REPO_ROOT / "doctrine-outbox.config.json")
    clone = os.environ.get("FACTORY_BUS_CLONE", "")
    on_bus, bus_keys, tip, snapshot_ct = _bus_cards_on_record(mod, clone=clone)
    problems = tracked_card_id_problems(mod, REPO_ROOT, "HEAD", on_bus, bus_keys, retired=RETIRED_CARDS,
                                        snapshot_ct=snapshot_ct, clone=clone, tip=tip)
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
        if args[0] == "config":
            return self.config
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
    assert [k for k in _bus_git_env() if k.upper().startswith("GIT_")] == ["GIT_NO_LAZY_FETCH"]
    assert _bus_git_env()["GIT_NO_LAZY_FETCH"] == "1"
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
                f"## {mod.PROJECT}/{card_id}\nrule: a rule{note}.\n")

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
    assert codes() == ["DUPLICATE_CARD_ID_IN_OUTBOX", "CARD_ID_ALREADY_ON_BUS"]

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
    head = f"---\ntarget: {mod.CARDS_TARGET}\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n---\n## {mod.PROJECT}/new-first\n"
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
                           f"## {probe_id}\nrule: a rule.\n"}, "file it\n", env=dated(time.time() - 1797200000))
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
    return (f"---\ntarget: {target or mod.CARDS_TARGET}\nkind: trap\nsource_commit: PENDING\nlaw4: attested\n---\n"
            f"{heading}\n{rule}\n")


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
    with pytest.raises(AssertionError, match="unread"):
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


def test_r4_any_number_of_pending_ids_is_read_within_the_command_line_limit(tmp_path):
    """A8: 403 pending ids of 60 `a`s and a four-digit suffix: no git command the guard runs is longer than the Windows limit
    (32767), and the answer is a verdict, not WinError 206."""
    project, cfg, mod = _r4_project(tmp_path, "a8")
    pending = {f"{mod.PROJECT}/{'a' * 60}{n:04d}": "0" * 16 for n in range(403)}
    lengths: list[int] = []
    real = mod.git_try
    mod.git_try = lambda repo, *args, **kw: lengths.append(sum(len(a) + 1 for a in args)) or real(repo, *args, **kw)
    assert _ids_rekeyed_since(mod, project, git(project, "rev-parse", "HEAD"), pending, 0) == {}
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


def test_r4_grep_batches_cover_every_id_once_within_the_budget():
    """The batching A8 rests on, over generated id lists: every id once, in order, and no batch over budget unless it is one id."""
    for n in (0, 1, 2, 50, 403, 1000):
        for width in (1, 20, 64, 300):
            ids = [f"mlv-app/{'b' * width}{i:04d}" for i in range(n)]
            for budget in (100, 1000, 8000):
                batches = _grep_batches(ids, budget)
                assert [i for b in batches for i in b] == ids
                assert all(len(b) == 1 or sum(len(i) + 4 for i in b) <= budget for b in batches)
