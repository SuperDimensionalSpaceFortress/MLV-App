import contextlib
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from collections import Counter
from datetime import timedelta
from pathlib import Path, PurePosixPath
from unittest.mock import patch

from jsonschema import Draft202012Validator

from .autonomous_golden_authority import (
    signer_commitment,
    validate_promotion_receipt_semantics,
    validate_signer_receipt_semantics,
)

from . import core as hygiene_core
from .closeout import (
    approve_transaction,
    evaluate_closeout_triggers,
    open_transaction,
    record_agent_review,
    record_codex_recommendation,
    sign_closeout_payload,
    transaction_status,
    tx_hash,
    validate_transaction_apply,
)
from .core import (
    IMPLEMENTED_CANDIDATE_KINDS,
    IMPLEMENTED_CLOSEOUT_ACTION_IDS,
    IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS,
    IMPLEMENTED_CLOSEOUT_PUBLISH_MODES,
    IMPLEMENTED_CLOSEOUT_TRIGGER_SIGNAL_IDS,
    IMPLEMENTED_DASHBOARD_ACTION_IDS,
    IMPLEMENTED_RISK_TIERS,
    HygieneError,
    dirty_recommendation,
    is_reparse_point,
    load_config,
    run_apply,
    run_scan,
    stable_id,
    verify_policy,
)
from .ci_pipeline_part_plan import (
    ONCE_PER_RUN_OWNERS,
    once_per_run_owners as _once_per_run_owners,
    strategy_block as _strategy_block,
    stray_matrix_part_lines as _stray_matrix_part_lines,
)
from .protected_check_router import RouteError, build_receipt, classify_paths
from .sealed_real_clip_receipt import SealedReceiptError, validate_sealed_receipt


ROOT = Path(__file__).resolve().parents[2]
CODEQL_STORAGE_MODEL_DIR = (
    ROOT / ".github" / "codeql" / "extensions" / "agent-bridge-storage-python"
)
EXPECTED_CODEQL_STORAGE_PACK = {
    "name": "layibabalola/agent-bridge-storage-python-models",
    "version": "0.0.0",
    "library": True,
    "extensionTargets": {"codeql/python-all": "*"},
    "dataExtensions": ["models/**/*.yml"],
}
EXPECTED_CODEQL_STORAGE_MODEL = {
    "extensions": [
        {
            "addsTo": {
                "pack": "codeql/python-all",
                "extensible": "barrierModel",
            },
            "data": [
                [
                    "core.storage.StorageCapability",
                    "Member[validate].ReturnValue",
                    "path-injection",
                ]
            ],
        }
    ]
}

PYTHON_LOCK_ROOTS = {
    ".github/requirements/pip.txt": {"pip"},
    ".github/requirements/lock-tools.txt": {"pip", "pip-tools"},
    ".github/requirements/repo-hygiene.txt": {"jsonschema"},
    ".github/requirements/aqtinstall.txt": {"aqtinstall"},
    "tools/agent-bridge/requirements.txt": {
        "hypothesis",
        "mcp",
        "psutil",
        "websockets",
    },
    "tools/agent-bridge/requirements-test.txt": {
        "hypothesis",
        "mcp",
        "psutil",
        "pytest",
        "websockets",
    },
}


# Platform-conditional transitives the Windows lock generation carries. A lock
# regenerated off-platform (for example a Dependabot run on Linux) silently
# drops these, and CI then fails on the Windows runner. Each must stay pinned
# with hashes (the parser below rejects unhashed pins).
PYTHON_LOCK_REQUIRED_WINDOWS_PINS = {
    ".github/requirements/aqtinstall.txt": {"backports-zstd"},
    "tools/agent-bridge/requirements.txt": {"colorama", "pywin32"},
    "tools/agent-bridge/requirements-test.txt": {"colorama", "pywin32"},
}


def parse_hashed_requirement_lock(path: Path) -> dict[str, str]:
    """Return normalized package pins after enforcing the lock-file grammar."""
    logical_lines: list[str] = []
    current = ""
    for raw_line in path.read_text(encoding="utf-8").splitlines():
        stripped = raw_line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        continued = stripped.endswith("\\")
        fragment = stripped[:-1].strip() if continued else stripped
        current = f"{current} {fragment}".strip()
        if not continued:
            logical_lines.append(current)
            current = ""
    if current:
        raise AssertionError(f"unterminated continuation in {path}")

    pins: dict[str, str] = {}
    for entry in logical_lines:
        if re.search(r"(?:^|\s)(?:-e|-[rci]|--index-url|--extra-index-url|--trusted-host)(?:\s|=)", entry):
            raise AssertionError(f"forbidden requirement option in {path}: {entry}")
        if " @ " in entry or "://" in entry:
            raise AssertionError(f"direct URL or VCS requirement in {path}: {entry}")
        pin = re.match(r"^([A-Za-z0-9_.-]+)==([^\s;]+)(?:\s*;[^\s]+(?:\s+[^\s]+)*)?\s+", entry)
        if pin is None:
            raise AssertionError(f"non-exact requirement in {path}: {entry}")
        hashes = re.findall(r"--hash=sha256:([0-9a-f]{64})(?:\s|$)", entry)
        if not hashes:
            raise AssertionError(f"unhashed requirement in {path}: {entry}")
        without_hashes = re.sub(r"\s*--hash=sha256:[0-9a-f]{64}", "", entry).strip()
        if without_hashes != entry[: pin.end()].strip():
            raise AssertionError(f"unexpected lock token in {path}: {entry}")
        normalized_name = re.sub(r"[-_.]+", "-", pin.group(1)).lower()
        if normalized_name in pins:
            raise AssertionError(f"duplicate package pin in {path}: {normalized_name}")
        pins[normalized_name] = pin.group(2)
    if not pins:
        raise AssertionError(f"empty Python dependency lock: {path}")
    return pins


def assert_exact_codeql_storage_model(test_case: unittest.TestCase, model: dict) -> None:
    """Keep the CodeQL exception at the reviewed capability return boundary."""
    test_case.assertEqual(model, EXPECTED_CODEQL_STORAGE_MODEL)


def git(cwd: Path, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    result = subprocess.run(["git", *args], cwd=str(cwd), text=True, capture_output=True)
    if check and result.returncode != 0:
        raise AssertionError(result.stderr or result.stdout)
    return result


def workflow_job_timeouts(workflow_text: str) -> dict[str, int | None]:
    """Map each job id to its job-level ``timeout-minutes``, or None when it has none.

    Only a literal integer at job-key indent (4 spaces) is a bound on the job. A
    step-level timeout (deeper indent), an expression, or a longer number that merely
    starts with the expected digits is not, so each reads as None or as its own value.
    """
    jobs_text = workflow_text[workflow_text.index("\njobs:") :]
    matches = list(re.finditer(r"(?m)^  ([a-z0-9-]+):\r?$", jobs_text))
    timeouts: dict[str, int | None] = {}
    for index, match in enumerate(matches):
        end = matches[index + 1].start() if index + 1 < len(matches) else len(jobs_text)
        found = re.search(
            r"(?m)^    timeout-minutes:[ \t]*(\d+)[ \t]*(?:#.*)?\r?$", jobs_text[match.start() : end]
        )
        timeouts[match.group(1)] = int(found.group(1)) if found else None
    return timeouts


def merge_group_trigger_problem(trigger_section: str) -> str | None:
    """Why the workflow's trigger block is not the merge-group run on every master commit, or None."""
    if "  merge_group:\n    types: [checks_requested]\n" not in trigger_section:
        return "merge_group: types: [checks_requested] is missing"
    if re.search(r"(?m)^  merge_group:\n(?:    .*\n)*?    branches(?:-ignore)?:", trigger_section):
        return "merge_group carries a branches filter, so a master queue commit may not run"
    return None


# CI-TESTS-WALL-TIME-1: shard 8's guardrails step gave these to repo-hygiene-python-windows-slot-heavy.
# CI-TESTS-WALL-TIME-1 (adversary r3 A1): the jobs queued behind windows-dispatch-order. A default success()
# condition would look at the whole upstream chain, so a failed route would skip them all; this one looks at
# the dispatch job alone and still stops on a cancelled run.
DISPATCH_ORDER_IF = "    if: ${{ !cancelled() && needs.windows-dispatch-order.result == 'success' }}"
# These six may be skipped when the gate fails: the Windows hygiene aggregate (a required context that
# runs under `always()`) fails on any result but success.
DISPATCH_ORDER_JOBS = [
    "repo-hygiene-python-windows-shard",
    "repo-hygiene-python-windows-containment",
    "repo-hygiene-python-windows-coordination-heavy",
    "repo-hygiene-python-windows-guardrails-heavy",
    "repo-hygiene-python-windows-slot-heavy",
    "repo-hygiene-python-windows-unittest-heavy",
]
# CI-TESTS-WALL-TIME-1 r4 (B1): a required context with no aggregate must never be skipped, because GitHub
# accepts a skipped required check. Batch Compile runs under `always()` and its first step fails unless
# the gate succeeded, so a failed or cancelled gate leaves the context red, not skipped.
DISPATCH_ORDER_ALWAYS_IF = "    if: ${{ always() }}"
DISPATCH_ORDER_REQUIRED_JOBS = ["batch-compile"]
REQUIRED_CONTEXT_NAMES = (
    "Repo Hygiene Python (ubuntu-latest)",
    "Repo Hygiene Python (windows-latest)",
    "Batch Compile",
    "Windows Product Oracles",
    "Windows GUI Pilot",
)
# Windows GUI Pilot predates this card: `always() && !cancelled()` skips it only when the whole run is
# cancelled, and the two aggregates (`always()`) still fail that run. Pinned at "gui_job" in
# test_workflow_protected_check_routes_are_exact; moving it to `always()` is a separate change.
CANCEL_ONLY_SKIP_REQUIRED_JOBS = {"windows-gui-pilot"}
# The shell and job-level env a required job's guard steps may run under: Batch Compile's own defaults
# and Qt variables. The aggregates set neither.
ALLOWED_GUARD_JOB_SHELL = "pwsh -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \". '{0}'\""
ALLOWED_GUARD_JOB_ENV = {"QT_VERSION", "QT_OUTPUT_DIR"}
# A guard step's env and run bodies sit ten spaces in, under the step's own eight-space keys.
GUARD_STEP_BODY_INDENT = " " * 10


def required_context_skip_problems(
    workflow_text: str, required_names: tuple[str, ...] = REQUIRED_CONTEXT_NAMES
) -> list[str]:
    """Why a required check context could read as passing without its work having passed.

    GitHub counts a skipped required check as satisfied, so every required context must either carry no
    job-level `if:`, or run under `always()` with a first step that fails unless every job it needs
    succeeded. `always() && !cancelled()` is accepted only for the jobs named in
    CANCEL_ONLY_SKIP_REQUIRED_JOBS; any other condition can be false with nothing to turn that into a failure.
    """
    workflow = workflow_text.replace("\r\n", "\n")
    jobs_text = workflow[workflow.index("\njobs:") :]
    matches = list(re.finditer(r"(?m)^  ([a-z0-9-]+):$", jobs_text))
    found: dict[str, tuple[str, str, str]] = {}
    for index, match in enumerate(matches):
        end = matches[index + 1].start() if index + 1 < len(matches) else len(jobs_text)
        header, _, steps = jobs_text[match.start() : end].partition("\n    steps:\n")
        header = re.sub(r"(?m)^[ \t]*#.*$", "", header)
        name = re.search(r"(?m)^    name: (.+)$", header)
        if name and name.group(1).strip() in required_names:
            found[name.group(1).strip()] = (match.group(1), header, steps)
    problems: list[str] = []
    for required in required_names:
        if required not in found:
            problems.append(f"{required}: no job carries this name")
            continue
        job_id, header, steps = found[required]
        # YAML spells one key many ways (`"needs"`, `'if'`, `? if`, a merge key, an alias, a same-indent
        # sequence), and none of them is read here, so a header that uses one is refused, not guessed at
        # (adversary r5 A2). Every key this check looks for is then a plain one.
        if re.search(r"(?m)^[ \t]*(?:[\"'?&*!]|<<)|^ {4}- ", header):
            problems.append(f"{required} ({job_id}): a quoted or complex YAML key in the job header is not parsed by this check")
            continue
        conditions = [c.strip() for c in re.findall(r"(?m)^    [\"']?if[\"']?[ \t]*:[ \t]*(.*)$", header)]
        needed: list[str] = []
        for needs in re.findall(r"(?m)^    [\"']?needs[\"']?[ \t]*:[ \t]*(.*)$", header):
            needed += [n.strip() for n in needs.strip("[]").split(",") if n.strip()]
        if not conditions:
            # No `if:` means the implicit success(): the job is skipped when any job it needs did not succeed.
            if needed:
                problems.append(f"{required} ({job_id}): no `if:` but needs {needed}, so it is skipped when one fails")
            continue
        if conditions == ["${{ always() && !cancelled() }}"] and job_id in CANCEL_ONLY_SKIP_REQUIRED_JOBS:
            continue
        if conditions != ["${{ always() }}"]:
            problems.append(f"{required} ({job_id}): `if: {conditions}` can skip the required check")
            continue
        # What the guard steps run under must be the repo's own, not just the steps themselves (adversary
        # r4 pass 7 A1): a job-level `defaults.run.shell` such as `pwsh -Command "exit 0; # {0}"` runs
        # every step through a wrapper that exits before the guard's script, and a top-level `defaults:`
        # or `env:` reaches every job. `needs` in block style is not parsed here, so it is refused.
        top_level = workflow[: workflow.index("\njobs:")]
        if re.search(r"(?m)^[\"']?(?:defaults|env)[\"']?[ \t]*:", top_level):
            problems.append(f"{required} ({job_id}): the workflow sets top-level defaults or env")
        if re.search(r"(?m)^(?:[\"'?&*!]|<<)", top_level):
            problems.append(f"{required} ({job_id}): the top-level keys include a quoted or complex one, which is not parsed")
        if re.search(r"(?m)^    [\"']?needs[\"']?[ \t]*:[ \t]*(?:#.*)?$", header):
            problems.append(f"{required} ({job_id}): block-style `needs:` is not parsed by this check")
        shells = [s.strip() for s in re.findall(r"(?m)^        [\"']?shell[\"']?[ \t]*:[ \t]*(.*)$", header)]
        defaults_present = re.search(r"(?m)^    [\"']?defaults[\"']?[ \t]*:", header) is not None
        if defaults_present and (
            shells != [ALLOWED_GUARD_JOB_SHELL]
            or re.search(r"(?m)^        [\"']?working-directory[\"']?[ \t]*:", header)
        ):
            problems.append(f"{required} ({job_id}): job defaults {shells} are not the repo's pinned shell")
        if not defaults_present and shells:
            problems.append(f"{required} ({job_id}): a shell is set outside a job `defaults:` block")
        # The job's own `env:` block, read line by line (the indented lines under its key), not with a
        # regex whose indent and `[^\n]*` both match spaces.
        header_lines = header.split("\n")
        job_env_lines: list[str] | None = None
        for at, header_line in enumerate(header_lines):
            if re.fullmatch(r"    [\"']?env[\"']?[ \t]*:[ \t]*", header_line):
                job_env_lines = []
                for following in header_lines[at + 1 :]:
                    if not following.strip():
                        continue  # a blank line (a stripped comment too) does not end the block (adversary r5 A3)
                    if not following.startswith("      "):
                        break
                    job_env_lines.append(following)
                break
        if re.search(r"(?m)^    [\"']?env[\"']?[ \t]*:[ \t]*\S", header):
            problems.append(f"{required} ({job_id}): job env is not a plain block")
        if job_env_lines is not None:
            env_keys = set(re.findall(r"(?m)^      ([A-Za-z_][A-Za-z0-9_]*)[ \t]*:", "\n".join(job_env_lines)))
            if env_keys - ALLOWED_GUARD_JOB_ENV:
                problems.append(f"{required} ({job_id}): job env sets {sorted(env_keys - ALLOWED_GUARD_JOB_ENV)}")
        parts = [p for p in re.split(r"(?m)^      - ", re.sub(r"(?m)^[ \t]*#.*$", "", steps)) if p.strip()]
        guarded: set[str] = set()
        for part in parts:
            if "needs." in part and ".result" in part:
                guarded_need, problem = required_guard_step_problem(part)
                if problem:
                    problems.append(f"{required} ({job_id}): guard step `{part.splitlines()[0].strip()}` {problem}")
                elif guarded_need:
                    guarded.add(guarded_need)
        if needed and not (parts and "needs." in parts[0] and ".result" in parts[0]):
            problems.append(f"{required} ({job_id}): the first step is not a guard on its needs")
        for need in needed:
            if need not in guarded:
                problems.append(f"{required} ({job_id}): no valid guard step fails unless {need} succeeded")
    return problems


def required_guard_step_problem(step: str) -> tuple[str | None, str | None]:
    """Check one step that tests a needed job's result; return (the job id it guards, the problem or None).

    The step may hold only `name`, `env` and `run` (a step-level `if`, `continue-on-error` or `shell` can
    disable or redirect it), bind exactly one variable to `needs.<job>.result`, and run nothing but print
    lines followed by one assertion on that variable. Any other line, such as `exit 0` or a reassignment of
    the variable, is a way to make the guard pass while the job it guards failed.
    """
    body = "        " + step.rstrip("\n") + "\n"
    keys = re.findall(r"(?m)^        [\"']?([A-Za-z-]+)[\"']?[ \t]*:", body)
    if sorted(keys) != ["env", "name", "run"]:
        return None, f"holds keys {sorted(keys)}, not exactly name, env and run"
    # The name / env / run shape is read line by line, never with one regex over the indented bodies: an
    # indent and a `[^\n]*` that both match spaces split a long whitespace line exponentially many ways
    # when the match fails (CodeQL, CI-TESTS-WALL-TIME-1 r5).
    lines = body.split("\n")[:-1]
    env_end = 2
    while env_end < len(lines) and lines[env_end].startswith(GUARD_STEP_BODY_INDENT):
        env_end += 1
    if not (
        len(lines) > env_end + 1
        and env_end > 2
        and lines[0].startswith("        name:")
        and lines[1] == "        env:"
        and lines[env_end] == "        run: |"
        and all(line.startswith(GUARD_STEP_BODY_INDENT) for line in lines[env_end + 1 :])
    ):
        return None, "is not the name / env / run shape"
    env_lines = [line.strip() for line in lines[2:env_end] if line.strip()]
    binding = re.fullmatch(r"([A-Z_]+): \$\{\{ needs\.([a-z0-9-]+)\.result \}\}", env_lines[0]) if len(env_lines) == 1 else None
    if not binding:
        return None, "does not bind exactly one variable to needs.<job>.result"
    var, need = binding.groups()
    run_lines = [line.strip() for line in lines[env_end + 1 :] if line.strip()]
    if not run_lines:
        return None, "has an empty run body"
    assertion = re.fullmatch(rf'test "\${var}" = "success"|if \(\$env:{var} -ne \'success\'\) {{ throw "[^"`;|&<>()]*" }}', run_lines[-1])
    if not assertion:
        return None, f"does not end with an assertion that {var} is success"
    for line in run_lines[:-1]:
        # Literal text plus the bound variable only: a `${{ }}` expression or any other `$` could carry
        # a quote and `; exit 0` into the rendered command (adversary r4 pass 7 A2).
        # No backslash either: in bash `\"` ahead of the closing quote swallows the assertion line into the string.
        text = re.fullmatch(r'(?:echo|Write-Output) "([^"`;|&<>(){}\\]*)"', line)
        if not text or re.search(r"\$", re.sub(rf"\$(?:env:)?{var}\b", "", text.group(1))):
            return None, f"runs `{line}`, which is not a print line of literal text"
    return need, None


SLOT_HEAVY_PATHS = [
    "tests\\coordination\\test_heavy_slot_ab.py",
    "tests\\coordination\\test_heavy_slot_order_proof.py",
    "tests\\coordination\\test_lane_dirty_save.py",
]


class RepoHygieneTests(unittest.TestCase):
    def test_job_timeout_pin_rejects_an_absent_or_unbounded_deadline(self) -> None:
        def workflow(job_header: str) -> str:
            return (
                "on:\n  pull_request:\n\npermissions:\n  contents: read\n\njobs:\n"
                "  repo-hygiene-python:\n"
                "    name: Repo Hygiene Python\n"
                f"{job_header}"
                "    runs-on: windows-latest\n"
                "    steps:\n"
                "      - name: Run tests\n"
                "        timeout-minutes: 75\n"
                "        run: python -m unittest\n"
            )

        bounded = workflow("    timeout-minutes: 75\n")
        self.assertEqual(workflow_job_timeouts(bounded), {"repo-hygiene-python": 75})
        self.assertEqual(
            workflow_job_timeouts(bounded.replace("\n", "\r\n")), {"repo-hygiene-python": 75}
        )
        self.assertEqual(
            workflow_job_timeouts(workflow("    timeout-minutes: 75  # measured margin\n")),
            {"repo-hygiene-python": 75},
        )
        # Removed: the step-level 75 must not stand in for the missing job-level deadline.
        self.assertEqual(workflow_job_timeouts(workflow("")), {"repo-hygiene-python": None})
        # An expression or a value the pin does not name is not the pinned bound.
        self.assertEqual(
            workflow_job_timeouts(workflow("    timeout-minutes: ${{ vars.CAP }}\n")),
            {"repo-hygiene-python": None},
        )
        self.assertEqual(
            workflow_job_timeouts(workflow("    timeout-minutes: 750\n")),
            {"repo-hygiene-python": 750},
        )
        self.assertEqual(
            workflow_job_timeouts(workflow("    timeout-minutes: 0\n")),
            {"repo-hygiene-python": 0},
        )

    def setUp(self) -> None:
        self.tempdir = Path(tempfile.mkdtemp(prefix="repo-hygiene-test-"))
        self.repo_counter = 0

    def tearDown(self) -> None:
        shutil.rmtree(self.tempdir, ignore_errors=True)

    def init_repo(self) -> Path:
        self.repo_counter += 1
        repo = self.tempdir / ("repo" if self.repo_counter == 1 else f"repo-{self.repo_counter}")
        repo.mkdir()
        git(repo, "init", "-b", "master")
        git(repo, "config", "user.email", "test@example.invalid")
        git(repo, "config", "user.name", "Test User")
        (repo / "README.md").write_text("hello\n", encoding="utf-8")
        (repo / ".gitignore").write_text(
            "\n".join(
                [
                    ".claude-state/",
                    ".claude/worktrees/",
                    ".hypothesis/",
                    "**/__pycache__/",
                    "*.pyc",
                    "monitor-probe.runtime.json",
                    "platform/qt/FFmpeg/ffmpeg.exe",
                    "",
                ]
            ),
            encoding="utf-8",
        )
        git(repo, "add", "README.md", ".gitignore")
        git(repo, "commit", "-m", "initial")
        policy_dir = repo / "tools" / "repo-hygiene"
        policy_dir.mkdir(parents=True)
        shutil.copy(ROOT / "tools" / "repo-hygiene" / "hygiene.config.json", policy_dir / "hygiene.config.json")
        shutil.copy(ROOT / "tools" / "repo-hygiene" / "POLICY.md", policy_dir / "POLICY.md")
        shutil.copy(ROOT / "tools" / "repo-hygiene" / "closeout.contract.json", policy_dir / "closeout.contract.json")
        return repo

    def test_sealed_real_clip_receipt_schema_and_semantics_fail_closed(self) -> None:
        schema_path = (
            ROOT
            / "tools"
            / "repo_hygiene"
            / "sealed-real-clip-ab-receipt.schema.json"
        )
        tracked = subprocess.run(
            [
                "git",
                "ls-files",
                "--",
                "receipts/sealed-real-clip-ab-*.json",
            ],
            cwd=ROOT,
            capture_output=True,
            check=True,
            text=True,
        )
        receipt_paths = [
            ROOT / line
            for line in tracked.stdout.splitlines()
            if line.strip()
        ]
        self.assertGreater(len(receipt_paths), 0, "sealed receipt inventory is empty")
        self.assertEqual(
            sorted(receipt_paths),
            receipt_paths,
            "tracked sealed receipt inventory is not deterministic",
        )
        schema = json.loads(schema_path.read_text(encoding="utf-8"))
        Draft202012Validator.check_schema(schema)
        receipts = []
        for receipt_path in receipt_paths:
            with self.subTest(receipt=str(receipt_path.relative_to(ROOT))):
                receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
                validate_sealed_receipt(
                    receipt,
                    repo_root=ROOT,
                    require_git_objects=True,
                )
                receipts.append(receipt)

        receipt = receipts[-1]

        hostile_mutations = []
        hostile = json.loads(json.dumps(receipt))
        hostile["scope"]["mergeAuthority"] = True
        hostile_mutations.append(("merge authority", hostile))
        hostile = json.loads(json.dumps(receipt))
        hostile["retention"]["hostedPromotionRequired"] = False
        hostile_mutations.append(("hosted requirement", hostile))
        hostile = json.loads(json.dumps(receipt))
        hostile["candidate"]["productTree"] = hostile["baseline"]["protectedProductTree"]
        hostile_mutations.append(("same tree", hostile))
        hostile = json.loads(json.dumps(receipt))
        hostile["clips"][0]["afterScreenshotSha256"] = "F" * 64
        hostile_mutations.append(("screenshot substitution", hostile))
        hostile = json.loads(json.dumps(receipt))
        hostile["clips"][0]["sameScreenshotSha256"] = False
        hostile["clips"][0]["changedSampleRatio"] = 0.00003
        hostile["clips"][0]["maxAbsRgbDelta"] = 6
        hostile_mutations.append(("contradictory PASS measurement", hostile))
        hostile = json.loads(json.dumps(receipt))
        hostile["clips"].append(json.loads(json.dumps(hostile["clips"][0])))
        hostile_mutations.append(("duplicate clip", hostile))
        hostile = json.loads(json.dumps(receipt))
        hostile["coverage"]["availableAndPassed"] -= 1
        hostile_mutations.append(("count mismatch", hostile))
        hostile = json.loads(json.dumps(receipt))
        hostile["unknownAuthoritySurface"] = True
        hostile_mutations.append(("unknown field", hostile))

        for label, hostile in hostile_mutations:
            with self.subTest(label=label), self.assertRaises(SealedReceiptError):
                validate_sealed_receipt(
                    hostile,
                    repo_root=ROOT,
                    require_git_objects=False,
                )

    def signed(self, tx: dict, artifact_type: str, payload: dict, actor_id: str = "codex-test") -> dict:
        payload = json.loads(json.dumps(payload))
        payload["provenance"] = {
            "artifact_type": artifact_type,
            "actor_id": actor_id,
            "session_id": "test-session",
            "adapter_id": "unit-test",
            "key_hash": tx["state"]["provenance_key_hashes"][artifact_type],
            "signature": "",
        }
        payload["provenance"]["signature"] = sign_closeout_payload(
            tx["tx_id"],
            artifact_type,
            payload,
            tx["trusted_provenance_keys"][artifact_type],
        )
        return payload

    def record_recommendation(self, repo: Path, tx: dict, payload: dict) -> dict:
        return record_codex_recommendation(
            repo,
            tx["tx_id"],
            self.signed(tx, "codex_recommendation", payload),
            provenance_key=tx["trusted_provenance_keys"]["codex_recommendation"],
        )

    def record_review(self, repo: Path, tx: dict, payload: dict, actor_id: str = "reviewer-test") -> dict:
        return record_agent_review(
            repo,
            tx["tx_id"],
            self.signed(tx, "agent_review", payload, actor_id=actor_id),
            provenance_key=tx["trusted_provenance_keys"]["agent_review"],
        )

    def approve_closeout(self, repo: Path, tx: dict, payload: dict) -> dict:
        return approve_transaction(
            repo,
            tx["tx_id"],
            self.signed(tx, "approval", payload, actor_id="approver-test"),
            tx["trusted_approval_nonce"],
            provenance_key=tx["trusted_provenance_keys"]["approval"],
            recommendation_provenance_key=tx["trusted_provenance_keys"]["codex_recommendation"],
            review_provenance_key=tx["trusted_provenance_keys"]["agent_review"],
        )

    def validate_apply(self, repo: Path, tx: dict) -> dict:
        return validate_transaction_apply(
            repo,
            tx["tx_id"],
            approval_provenance_key=tx["trusted_provenance_keys"]["approval"],
        )

    def test_policy_verifier_passes_for_repo_config_docs_and_tests(self) -> None:
        result = verify_policy(ROOT)
        self.assertTrue(result["ok"], result["failures"])
        self.assertIn("policy_hash", result)
        for tier in IMPLEMENTED_RISK_TIERS:
            self.assertIn(tier, load_config(ROOT)["portability"]["risk_tiers"])
        for kind in IMPLEMENTED_CANDIDATE_KINDS:
            self.assertIn(kind, load_config(ROOT)["portability"]["candidate_kinds"])
        for kind in IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS:
            self.assertIn(kind, load_config(ROOT)["portability"]["closeout_candidate_kinds"])
        for action in IMPLEMENTED_CLOSEOUT_ACTION_IDS:
            self.assertIn(action, load_config(ROOT)["portability"]["closeout_action_ids"])
        for mode in IMPLEMENTED_CLOSEOUT_PUBLISH_MODES:
            self.assertIn(mode, load_config(ROOT)["portability"]["closeout_publish_modes"])
            self.assertIn(mode, load_config(ROOT)["closeout"]["publish_modes"])
        self.assertIn("local_merge_only", IMPLEMENTED_CLOSEOUT_PUBLISH_MODES)
        self.assertIn("no_publish", IMPLEMENTED_CLOSEOUT_PUBLISH_MODES)
        for signal in IMPLEMENTED_CLOSEOUT_TRIGGER_SIGNAL_IDS:
            self.assertIn(signal, load_config(ROOT)["portability"]["closeout_trigger_signal_ids"])
        self.assertIn("repo-sweep-retained-blocker", IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS)
        self.assertIn("detached-dirty-worktree", IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS)
        self.assertIn("protected-worktree-cleanup", IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS)
        self.assertIn("remote-feature-branch", IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS)
        self.assertIn("foreign_dirty_integrated_branch_prune", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("detached_dirty_preserve", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("explicit_protected_worktree_cleanup", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("resolve_conflicts_with_agent", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("agent_remediation_surface_unavailable", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("protected-target-noop-closeout", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("evidence_preserving_prune_recovery", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("delete_remote_branch", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("remote_feature_clean_integrate", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("remote_feature_prune", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("retained_blocker_auto_remediation", IMPLEMENTED_CLOSEOUT_TRIGGER_SIGNAL_IDS)
        self.assertIn("agent_remediation_queue_consumer", IMPLEMENTED_CLOSEOUT_TRIGGER_SIGNAL_IDS)
        self.assertIn("protected_target_noop_closeout", IMPLEMENTED_CLOSEOUT_TRIGGER_SIGNAL_IDS)
        for action in IMPLEMENTED_DASHBOARD_ACTION_IDS:
            self.assertIn(action, load_config(ROOT)["portability"]["dashboard_action_ids"])

        self.assertTrue(load_config(ROOT)["closeout"]["auto_trigger"]["enabled"])
        self.assertFalse(load_config(ROOT)["closeout"]["allow_review_waiver"])
        self.assertIn("codex_desktop", load_config(ROOT)["closeout"]["trusted_approval_sources"])
        self.assertIn("codex_background_agent", load_config(ROOT)["closeout"]["allowed_review_sources"])
        contract = json.loads((ROOT / "tools" / "repo-hygiene" / "closeout.contract.json").read_text(encoding="utf-8"))
        self.assertIn("executor-handoff.json", contract["artifact_names"])
        self.assertIn("closeout-compare-result.json", contract["artifact_names"])
        self.assertIn("closeout-compare-result.schema.json", contract["artifact_names"])
        self.assertIn("agent-remediation-queue/*.json", contract["artifact_names"])
        self.assertIn("agent-remediation-results/*.json", contract["artifact_names"])
        self.assertIn("manual-prune/*.json", contract["artifact_names"])
        self.assertIn("manual-prune/*.bundle", contract["artifact_names"])
        self.assertTrue(contract["requires_signed_provenance"])
        self.assertTrue(contract["role_specific_provenance_keys"])
        self.assertEqual(contract["cli_secret_transport"], "environment")
        registry = load_config(ROOT)["root_registry"]
        for required in [".claude", ".claude-state", ".claude/worktrees", "tools/repo_hygiene", "tools/repo-hygiene"]:
            self.assertIn(required, registry)
        self.assertIn("osx_installer/BuildInstaller.sh", load_config(ROOT)["tracked_ignored_allowlist"])
        self.assertIn("tools/gpu/build-cuda.ps1", load_config(ROOT)["tracked_ignored_allowlist"])
        self.assertIn(".claude-state/probe.tmp", load_config(ROOT)["required_ignore_samples"]["must_be_ignored"])

    def test_codeql_storage_model_pack_schema_and_barrier_are_exact(self) -> None:
        """Default setup may trust only StorageCapability.validate's return value."""
        manifest_path = CODEQL_STORAGE_MODEL_DIR / "codeql-pack.yml"
        model_path = CODEQL_STORAGE_MODEL_DIR / "models" / "storage.model.yml"
        self.assertTrue(manifest_path.is_file())
        self.assertTrue(model_path.is_file())

        # JSON is a strict subset of YAML, so CodeQL accepts these model-pack
        # files while this cross-platform CI guard needs no YAML dependency.
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        model = json.loads(model_path.read_text(encoding="utf-8"))
        self.assertEqual(manifest, EXPECTED_CODEQL_STORAGE_PACK)
        assert_exact_codeql_storage_model(self, model)

        discovered_models = [
            path.relative_to(CODEQL_STORAGE_MODEL_DIR).as_posix()
            for path in CODEQL_STORAGE_MODEL_DIR.glob("models/**/*.yml")
        ]
        self.assertEqual(discovered_models, ["models/storage.model.yml"])

    def test_codeql_storage_model_rejects_broader_path_barriers(self) -> None:
        """Path/root constructors and generic canonicalizers are not sanitizers."""
        broader_barriers = [
            ["pathlib.Path", "ReturnValue", "path-injection"],
            [
                "core.storage.StorageCapability",
                "Member[bind_trusted].ReturnValue",
                "path-injection",
            ],
            [
                "core.storage",
                "Member[authorize_storage_root].ReturnValue",
                "path-injection",
            ],
            [
                "core.storage",
                "Member[_canonical_absolute_path].ReturnValue",
                "path-injection",
            ],
            ["core.storage.StorageCapability", "AnyMember.ReturnValue", "path-injection"],
            [
                "core.storage.StorageCapability",
                "Member[validate].ReturnValue",
                "command-injection",
            ],
        ]
        for barrier in broader_barriers:
            with self.subTest(barrier=barrier):
                candidate = json.loads(json.dumps(EXPECTED_CODEQL_STORAGE_MODEL))
                candidate["extensions"][0]["data"] = [barrier]
                with self.assertRaises(AssertionError):
                    assert_exact_codeql_storage_model(self, candidate)

    def test_c_variadic_and_typed_pixel_store_contracts_remain_safe(self) -> None:
        """Guard resolved UB contracts that ordinary output tests may not exercise."""
        blender = (ROOT / "platform" / "mlv_blender" / "MLVBlender.c").read_text(
            encoding="utf-8"
        )
        basic = (ROOT / "src" / "debayer" / "basic.c").read_text(encoding="utf-8")
        llrawproc = (
            ROOT / "src" / "mlv" / "llrawproc" / "llrawproc.c"
        ).read_text(encoding="utf-8")
        mcraw = (ROOT / "src" / "mlv" / "mcraw" / "mcraw.c").read_text(
            encoding="utf-8"
        )
        cube_lut = (ROOT / "src" / "processing" / "cube_lut.c").read_text(
            encoding="utf-8"
        )
        raw_processing = (
            ROOT / "src" / "processing" / "raw_processing.c"
        ).read_text(encoding="utf-8")
        array2d = (
            ROOT / "src" / "librtprocess" / "src" / "include" / "array2D.h"
        ).read_text(encoding="utf-8")
        ca_rt = (ROOT / "src" / "ca_correct" / "CA_correct_RT.c").read_text(
            encoding="utf-8"
        )
        ca = (
            ROOT / "src" / "librtprocess" / "src" / "preprocess" / "CA_correct.cc"
        ).read_text(encoding="utf-8")
        igv = (
            ROOT / "src" / "librtprocess" / "src" / "demosaic" / "igv.cc"
        ).read_text(encoding="utf-8")
        lmmse = (
            ROOT / "src" / "librtprocess" / "src" / "demosaic" / "lmmse.cc"
        ).read_text(encoding="utf-8")
        vng4 = (
            ROOT / "src" / "librtprocess" / "src" / "demosaic" / "vng4.cc"
        ).read_text(encoding="utf-8")
        dng = (ROOT / "src" / "dng" / "dng.c").read_text(encoding="utf-8")
        dng_reader = (ROOT / "src" / "dng" / "dng_reader.c").read_text(
            encoding="utf-8"
        )
        lj92 = (ROOT / "src" / "mlv" / "liblj92" / "lj92.c").read_text(
            encoding="utf-8"
        )
        video_mlv = (ROOT / "src" / "mlv" / "video_mlv.c").read_text(
            encoding="utf-8"
        )
        main_window = (ROOT / "platform" / "qt" / "MainWindow.cpp").read_text(
            encoding="utf-8"
        )
        aspect_policy = (
            ROOT / "src" / "batch" / "RawAspectStretchPolicy.h"
        ).read_text(encoding="utf-8")
        batch_runner = (ROOT / "src" / "batch" / "BatchRunner.cpp").read_text(
            encoding="utf-8"
        )
        # The WBAL (white balance) mode decoder lives ONCE, in ReceiptApplier; MainWindow delegates to it.
        receipt_applier = (ROOT / "src" / "batch" / "ReceiptApplier.cpp").read_text(
            encoding="utf-8"
        )

        self.assertIn('#include <inttypes.h>', blender)
        self.assertIn('"Exporting frame %" PRIu64 "/%" PRIu64', blender)
        self.assertNotIn('"Exporting frame %i/%i', blender)

        self.assertEqual(basic.count('allocation of %zu bytes failed.'), 2)
        self.assertNotIn('allocation of %u bytes failed.', basic)

        self.assertIn('raw_image_size / sizeof(*raw_image_buff) > 1000', llrawproc)
        self.assertIn('(unsigned int)raw_image_buff[1000]', llrawproc)
        self.assertIn('Proc_Black = %f', llrawproc)
        self.assertNotIn('Proc_Black = %d', llrawproc)

        self.assertIn('#include <inttypes.h>', mcraw)
        self.assertNotIn('%ld', mcraw)
        self.assertIn('size: %8" PRIu32', mcraw)
        self.assertIn('"File header is missing, invalid file"', mcraw)
        self.assertNotIn('invalid file:  %s", ctx->fd', mcraw)

        self.assertIn('Data line #%u values:', cube_lut)
        self.assertNotIn('Data line #%d values:', cube_lut)
        self.assertIn(
            'printf("LUT_1D_INPUT_RANGE %f %f\\n", inMin, inMax);',
            cube_lut,
        )
        self.assertIn(
            'printf("LUT_3D_INPUT_RANGE %f %f\\n", inMin, inMax);',
            cube_lut,
        )
        self.assertNotRegex(
            cube_lut,
            r'printf\("LUT_[13]D_INPUT_RANGE[^;]+&inMin',
        )

        self.assertIn('static inline void agx_store_float_triplet_fast', raw_processing)
        self.assertRegex(
            raw_processing,
            r'agx_store_float_triplet_fast\(agx_out_r,\s*agx_out_g,\s*agx_out_b,\s*'
            r'&pixg\[0\],\s*&pixg\[1\],\s*&pixg\[2\]\);',
        )
        self.assertNotIn(
            'agx_store_u16_triplet_fast(agx_out_r, agx_out_g, agx_out_b, '
            '&pixg[0], &pixg[1], &pixg[2]);',
            raw_processing,
        )

        self.assertIn("checked_element_count(w, h, offset)", array2d)
        self.assertIn("std::unique_ptr<T[]> pendingData", array2d)
        self.assertIn("std::unique_ptr<T*[]> pendingPtr", array2d)
        self.assertNotIn("new T[h * w]", array2d)
        self.assertNotIn("memset(data, 0, (size_t)w * (size_t)h", array2d)
        self.assertIn("size_t tile_pixels = 0;", ca_rt)
        self.assertIn(
            "const size_t RawDataTmp_sz = tile_pixels / 2u + tile_pixels % 2u;",
            ca_rt,
        )
        self.assertNotIn("calloc(TS*TS/2", ca_rt)
        self.assertIn("image_pixels > (size_t)INT_MAX", ca_rt)
        self.assertIn("const int64_t wideW", ca)
        self.assertIn("imageElements > static_cast<size_t>(std::numeric_limits<int>::max())", ca)
        self.assertIn("pixelCount > static_cast<size_t>(std::numeric_limits<int>::max())", igv)
        self.assertIn("planeElements > static_cast<size_t>(std::numeric_limits<int>::max())", lmmse)
        self.assertIn("width > std::numeric_limits<int>::max() / 16", vng4)
        self.assertIn("std::numeric_limits<int>::max()) / 8u", vng4)
        self.assertIn("const unsigned int requestedFlags = flgs", array2d)
        self.assertIn("flags = requestedFlags;", array2d)
        self.assertIn("bool is_locked() const noexcept", array2d)
        self.assertIn("int encoded_length = 0;", dng)
        self.assertNotIn("(int*)output_buffer_size", dng)
        self.assertIn("size_t output_buffer_capacity", dng)
        self.assertIn("(size_t)encoded_length > output_buffer_capacity", dng)
        self.assertIn("dng_data->image_capacity", dng)
        self.assertIn("decoded_pixels != expected_pixels", dng)
        self.assertIn("components != 1 && components != 2", dng)
        self.assertIn("decoded_bpp != (int)expected_bpp", dng)
        self.assertIn("output_buffer_capacity < expected_bytes", dng)
        self.assertIn("dng_data->image_size > dng_data->image_capacity", dng)
        self.assertIn("(total_bits & 15u) != 0", dng)
        self.assertIn("bits_address + 1u < packed_words", dng)
        self.assertIn("(height & 1) != 0", dng)
        self.assertIn("encoded_width * encoded_height > (INT_MAX - 200) / 3", dng)
        self.assertIn("info->width == 0 || info->height == 0", dng_reader)
        self.assertIn("pixels * sizeof(uint16_t)", dng_reader)
        self.assertIn("dng_reader_strip_allocation_size", dng_reader)
        self.assertIn("info->strip_byte_count > file_size - info->strip_offset", dng_reader)
        self.assertIn("pixels > (SIZE_MAX - 7u) / (size_t)bpp", dng_reader)
        self.assertIn("dng_reader_range_fits(ifd0_off, 2u, got)", dng_reader)
        self.assertIn("(INT_MAX - 200) / 3 / height", lj92)
        self.assertIn("if (rowcache == NULL) return LJ92_ERROR_NO_MEMORY;", lj92)
        self.assertIn("uint8_t *shrunk = realloc", lj92)
        self.assertIn("size_t compression_capacity = 0;", video_mlv)
        self.assertIn("compression_capacity > frame_capacity", video_mlv)
        self.assertIn("mlvRawFrameInputCapacity", video_mlv)
        self.assertIn("mlvDngSequenceGeometryIsRepresentable", video_mlv)
        self.assertIn("pixels > (size_t)INT_MAX / 3u", video_mlv)
        self.assertIn("mlvDngAsShotNeutralToWbGains", video_mlv)
        self.assertIn("mlvDngCfaPatternIsSupported", video_mlv)
        self.assertIn("fi->compression == DNG_READER_COMPRESSION_NONE", video_mlv)
        self.assertIn("uint32_t dng_wb_gains[3] = { 1024, 1024, 1024 }", video_mlv)
        self.assertIn("mlvDngDefaultScaleToSampling", video_mlv)
        self.assertIn("mlvDngAspectRatioIsSupported", video_mlv)
        self.assertIn("mlvDngBaselineExposureToBias", video_mlv)
        self.assertIn("video->RAWI.raw_info.dng_active_area", video_mlv)
        self.assertIn("video->RAWI.raw_info.crop.origin", video_mlv)
        self.assertIn("video->camid.cameraName[UNIQ]", video_mlv)
        self.assertIn("video->MLVI.sourceFpsNom     = fi->has_frame_rate", video_mlv)
        self.assertIn("video->EXPO.isoValue         = fi->has_iso", video_mlv)
        self.assertIn("FILE ** dng_files", video_mlv)
        self.assertIn("video->file = dng_files", video_mlv)
        self.assertIn("snprintf(error_message, 256", video_mlv)
        self.assertIn("dng_reader_processing_metadata_matches", dng_reader)
        self.assertIn("!have_bps", dng_reader)
        self.assertIn("positive_rationals", dng_reader)
        for strict_tag in (
            "tcPhotometricInterpretation",
            "tcSamplesPerPixel",
            "tcRowsPerStrip",
            "tcPlanarConfiguration",
            "tcCFARepeatPatternDim",
            "tcDefaultScale",
            "tcFrameRate",
            "tcDefaultCropOrigin",
            "tcDefaultCropSize",
            "tcBaselineExposure",
            "tcBaselineExposureOffset",
            "tcModel",
            "tcUniqueCameraModel",
            "tcExifIFD",
        ):
            self.assertIn(strict_tag, dng_reader)
        self.assertIn("enumeration_failed", dng_reader)
        self.assertIn("candidate->has_default_scale != expected->has_default_scale", dng_reader)
        self.assertIn("candidate->has_frame_rate != expected->has_frame_rate", dng_reader)
        self.assertIn("candidate->has_iso != expected->has_iso", dng_reader)
        self.assertIn("candidate->has_baseline_exposure != expected->has_baseline_exposure", dng_reader)
        self.assertIn("candidate->unique_camera_model", dng_reader)
        self.assertIn("processingWhiteBalanceControlsForAsShotNeutral", raw_processing)
        self.assertIn("best_error > 0.01", raw_processing)
        self.assertIn("processingWhiteBalanceControlsForAsShotNeutral", receipt_applier)
        self.assertIn("MLV_VIDEO_CLASS_FLAG_DNGSEQ ) == 0", receipt_applier)
        self.assertIn("ReceiptApplier::asShotWhiteBalanceControls(", main_window)
        self.assertIn("rawAspectStretchSelectionForRatio", main_window)
        self.assertIn("rawAspectStretchSelectionForRatio", aspect_policy)
        self.assertIn("effectiveStretchFactors", batch_runner)
        self.assertIn("width > UINT16_MAX || height > UINT16_MAX", video_mlv)
        self.assertIn("width < 3 || height < 3", video_mlv)
        self.assertIn("(size_t)frame_size > raw_frame_capacity - 4u", video_mlv)
        self.assertIn("dng_lj92_output_capacity", blender)
        self.assertIn("result_width > (size_t)UINT16_MAX", blender)
        self.assertIn("frame_size_compressed > compressed_capacity", blender)
        self.assertIn("export_failed = saveMlvHeaders", blender)
        self.assertIn("fclose(mlv_output_file) != 0", blender)
        self.assertIn("mlv->feather_right > usable_width - mlv->feather_left", blender)
        self.assertIn("Blender->output_width != (int)output_width", blender)
        self.assertIn("remove(OutputPath);", blender)
        self.assertIn("MLVBlenderInclusiveFrameRange", blender)
        self.assertIn("frame_count - 1u", blender)
        self.assertIn("MLVBlenderQuantize14", blender)
        self.assertIn("const float maximum = 16383.0f", blender)
        self.assertNotIn("getMlvWhiteLevel(mlv_object) = 2 << bitdepth - 1", blender)

    def test_ci_product_oracles_are_isolated_from_factory_bridge_failures(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        bridge_workflow = (ROOT / ".github" / "workflows" / "factory-bridge.yml").read_text(
            encoding="utf-8"
        )
        product_start = workflow.index("\n  windows-product-oracles-part:")
        gui_start = workflow.index("\n  windows-product-oracles:")
        bridge_start = bridge_workflow.index("\n  factory-bridge-regressions:")
        bridge_job = bridge_workflow[bridge_start:]
        product_job = workflow[product_start:gui_start]

        self.assertIn("permissions:\n  contents: read", workflow)
        self.assertIn("permissions:\n  contents: read", bridge_workflow)
        self.assertIn("Run agent bridge PowerShell launcher regressions", bridge_job)
        self.assertIn("Verify compatible MCP runtime", bridge_job)
        self.assertNotIn("factory-bridge-regressions:", workflow)
        self.assertNotIn("Run agent bridge PowerShell launcher regressions", product_job)
        self.assertIn("    needs: protected-check-route", product_job)
        self.assertIn("Run console_tests --check-golden", product_job)
        self.assertIn("Run pipeline_tests --check-golden (bounded shards)", product_job)
        self.assertIn("Record explicit product-oracle N/A", product_job)
        self.assertIn("outputs.product == 'true'", product_job)
        self.assertIn("    if: ${{ always() && !cancelled() }}", product_job)
        self.assertNotRegex(product_job, r"\n    if: \$\{\{ always\(\) \}\}")
        self.assertIn("needs.protected-check-route.result != 'success'", product_job)
        self.assertIn("outputs.product != 'true'", product_job)
        self.assertIn("outputs.product != 'false'", product_job)
        self.assertIn("outputs.product == 'false'", product_job)
        self.assertNotIn("outputs.product != 'true'\n        run:", product_job)

        requirements = (ROOT / "tools" / "agent-bridge" / "requirements.in").read_text(encoding="utf-8")
        self.assertIn("mcp>=1.27.0,<2.0.0", requirements.splitlines())
        lock = (ROOT / "tools" / "agent-bridge" / "requirements-test.txt").read_text(encoding="utf-8")
        self.assertRegex(lock, r"(?m)^mcp==1\.[0-9.]+ \\\r?$")
        self.assertNotIn("mcp==2.", lock)

        def assert_product_oracle_process_bounds(job: str) -> None:
            active_job = "\n".join(line.split("#", 1)[0] for line in job.splitlines())
            shard_mutations = re.findall(
                r"(?m)^\s*\$testsPerShard\s*(=|\+=|-=|\*=|/=|\+\+|--)\s*([^\r\n]*)$",
                active_job,
            )
            self.assertEqual(
                shard_mutations,
                [("=", "12")],
                "exact-name shards require one active literal 12 assignment and no later mutation",
            )
            wait_mutations = re.findall(
                r"(?m)^\s*(\[[^\]\r\n]+\])?\s*\$WaitMilliseconds\s*"
                r"(=|\+=|-=|\*=|/=|\+\+|--)\s*([^\r\n]*)$",
                active_job,
            )
            self.assertEqual(
                wait_mutations,
                [("[int]", "=", "240000")],
                "bounded children require one active typed 240-second default and no later mutation",
            )

        assert_product_oracle_process_bounds(product_job)
        shard_assignment = "          $testsPerShard = 12"
        wait_assignment = "              [int]$WaitMilliseconds = 240000"
        bound_falsifiers = (
            product_job.replace(shard_assignment, f"          # {shard_assignment.strip()}"),
            product_job.replace(shard_assignment, f"{shard_assignment}\n          $testsPerShard = 12 * 2"),
            product_job.replace(shard_assignment, f"{shard_assignment}\n          $testsPerShard += 12"),
            product_job.replace(
                wait_assignment,
                f"              # {wait_assignment.strip()}\n              [int]$WaitMilliseconds = 300000",
            ),
        )
        for falsified_job in bound_falsifiers:
            with self.assertRaises(AssertionError):
                assert_product_oracle_process_bounds(falsified_job)

    def test_contributor_governance_routes_stay_synchronized(self) -> None:
        documents = {
            name: (ROOT / name).read_text(encoding="utf-8")
            for name in ("CONTRIBUTING.md", "SUPPORT.md", "CHANGELOG.md")
        }
        contributing = documents["CONTRIBUTING.md"]
        support = documents["SUPPORT.md"]
        changelog = documents["CHANGELOG.md"]
        normalized_contributing = " ".join(contributing.split())
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        payload_manifest = json.loads(
            (ROOT / "tools" / "gates" / "vendored-native-payloads.json").read_text(
                encoding="utf-8"
            )
        )

        required_checks = (
            "Repo Hygiene Python (windows-latest)",
            "Repo Hygiene Python (ubuntu-latest)",
            "Batch Compile",
            "Windows GUI Pilot",
            "Windows Product Oracles",
        )
        protected_section = contributing.split(
            "The protected branch currently requires exactly these hosted checks:", 1
        )[1].lstrip().split("\n\n", 1)[0]
        self.assertEqual(
            tuple(re.findall(r"(?m)^- `([^`]+)`$", protected_section)),
            required_checks,
        )
        self.assertNotEqual(required_checks[0], required_checks[1])
        # Both hygiene names and the product-oracle name are sharded-check aggregators.
        for required_check in required_checks:
            self.assertIn(required_check, contributing)
            self.assertIn(f"\n    name: {required_check}\n", workflow.replace("\r\n", "\n"))

        self.assertIn("`Windows Product Oracles` runs independently", normalized_contributing)
        self.assertIn("It is a branch-protection required check", normalized_contributing)
        self.assertNotIn("not yet a branch-protection required check", normalized_contributing)
        self.assertIn("Bachelor", normalized_contributing)
        self.assertIn(
            "CPU or factory diagnostics from this VM do not prove CUDA behavior",
            normalized_contributing,
        )
        self.assertIn("pinned known-good build", normalized_contributing)
        self.assertIn("real 8-bit present path", normalized_contributing)

        for wrapper_command in (
            "pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "
            "tools\\testing\\run-windows-test.ps1 -Suite console",
            "pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "
            "tools\\testing\\run-windows-test.ps1 -Suite pipeline",
        ):
            self.assertIn(wrapper_command, contributing)

        bootstrap_fragments = (
            "$resolvedPython = py -3.13",
            "Python 3.13.15 is required",
            "-m venv $lockToolsVenv",
            "--only-binary=:all: --require-hashes -r .github\\requirements\\pip.txt",
            "--only-binary=:all: --require-hashes -r .github\\requirements\\lock-tools.txt",
            "& $lockPython -m pip check",
            "update-python-locks.ps1 -RepoRoot . -Python $lockPython -Check",
            "update-python-locks.ps1 -RepoRoot . -Python $lockPython -Upgrade",
        )
        for bootstrap_fragment in bootstrap_fragments:
            self.assertIn(bootstrap_fragment, contributing)
        self.assertLess(
            contributing.index(".github\\requirements\\pip.txt"),
            contributing.index("update-python-locks.ps1 -RepoRoot . -Python $lockPython -Check"),
        )
        self.assertLess(
            contributing.index(".github\\requirements\\lock-tools.txt"),
            contributing.index("update-python-locks.ps1 -RepoRoot . -Python $lockPython -Check"),
        )

        self.assertEqual(payload_manifest["redistribution_readiness"]["status"], "blocked")
        self.assertIn("--require-redistribution-ready", contributing)
        self.assertIn("py -3.13 -m tools.repo_hygiene.vendored_native_payloads", contributing)
        self.assertIn("PYTHON_31315=/absolute/path/to/python3.13", contributing)
        self.assertNotRegex(
            contributing,
            r"(?m)^(?:python|python3) -m tools\.repo_hygiene\.vendored_native_payloads",
        )
        self.assertIn(
            "currently marks redistribution readiness as `blocked`",
            normalized_contributing,
        )
        self.assertIn("[SECURITY.md](SECURITY.md)", contributing)
        self.assertIn("[SECURITY.md](SECURITY.md)", support)
        self.assertIn("https://github.com/ilia3101/MLV-App/issues", support)
        self.assertIn("Issues are disabled on this `layibabalola/MLV-App` fork", support)
        self.assertNotIn("https://github.com/layibabalola/MLV-App/issues", support)
        self.assertIn("does not promise a", support)
        self.assertIn("service level agreement", support)
        self.assertIn("## [Unreleased]", changelog)
        self.assertNotRegex(changelog, r"(?m)^## \[[0-9]+\.[0-9]+")

    def test_python_ci_dependencies_are_exact_hash_locked_and_reproducible(self) -> None:
        expected_python = (ROOT / ".python-version").read_text(encoding="utf-8").strip()
        self.assertEqual(expected_python, "3.13.15")

        attributes = (ROOT / ".gitattributes").read_text(encoding="utf-8").splitlines()
        for lf_contract in (
            ".python-version text eol=lf",
            ".github/requirements/*.in text eol=lf",
            ".github/requirements/*.txt text eol=lf",
            "tools/agent-bridge/requirements*.in text eol=lf",
            "tools/agent-bridge/requirements*.txt text eol=lf",
            "tools/dependencies/update-python-locks.ps1 text eol=lf",
        ):
            self.assertIn(lf_contract, attributes)

        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        bridge_workflow = (ROOT / ".github" / "workflows" / "factory-bridge.yml").read_text(
            encoding="utf-8"
        )
        self.assertEqual(workflow.count('python-version-file: ".python-version"'), 11)
        self.assertEqual(bridge_workflow.count('python-version-file: ".python-version"'), 1)
        # The moved job retains the same locked dependency policy; count both
        # reviewed workflow surfaces so relocation cannot weaken its checks.
        workflow += "\n" + bridge_workflow
        self.assertNotRegex(workflow, r"(?m)^\s+python-version:\s*")
        self.assertNotIn("pip install --upgrade", workflow)
        self.assertNotRegex(
            workflow,
            r"python -m pip install\s+(?:jsonschema|pytest|aqtinstall|mcp)(?:\s|[<>=\"'])",
        )

        allowed_locks = {path.replace("/", "\\") for path in PYTHON_LOCK_ROOTS}
        allowed_locks.update(PYTHON_LOCK_ROOTS)
        install_lines = [
            line.strip()
            for line in workflow.splitlines()
            if "-m pip install " in line
        ]
        self.assertEqual(len(install_lines), 23)
        for line in install_lines:
            for required_flag in (
                "--disable-pip-version-check",
                "--no-input",
                "--only-binary=:all:",
                "--require-hashes",
                " -r ",
            ):
                self.assertIn(required_flag, line, f"unsafe Python install command: {line}")
            lock_path = line.rsplit(" -r ", 1)[1].strip()
            self.assertIn(lock_path, allowed_locks, f"unapproved Python lock: {lock_path}")
        self.assertEqual(workflow.count("python -m pip check"), 11)

        observed_locks: dict[str, dict[str, str]] = {}
        for relative_path, roots in PYTHON_LOCK_ROOTS.items():
            lock_path = ROOT / relative_path
            self.assertTrue(lock_path.is_file(), f"missing Python lock: {relative_path}")
            pins = parse_hashed_requirement_lock(lock_path)
            self.assertTrue(roots.issubset(pins), f"{relative_path} lost direct roots")
            observed_locks[relative_path] = pins

        for relative_path, required in PYTHON_LOCK_REQUIRED_WINDOWS_PINS.items():
            self.assertTrue(
                required.issubset(observed_locks[relative_path]),
                f"{relative_path} lost Windows-conditional pins "
                f"{sorted(required - set(observed_locks[relative_path]))}; "
                "regenerate with tools/dependencies/update-python-locks.ps1 on Windows",
            )

        self.assertEqual(observed_locks[".github/requirements/pip.txt"]["pip"], "26.2.1")
        self.assertEqual(
            observed_locks[".github/requirements/lock-tools.txt"]["pip-tools"],
            "7.5.3",
        )
        self.assertTrue(
            observed_locks["tools/agent-bridge/requirements.txt"]["mcp"].startswith("1."),
            "the reviewed bridge API requires MCP 1.x",
        )
        self.assertTrue(
            observed_locks["tools/agent-bridge/requirements-test.txt"]["pytest"].startswith("8."),
            "pytest major updates require explicit review",
        )

        updater = (ROOT / "tools" / "dependencies" / "update-python-locks.ps1").read_text(
            encoding="utf-8"
        )
        for required_symbol in (
            'pip-tools 7.5.3',
            "[string[]]$PythonArguments = @()",
            'throw "-PythonArguments requires -Python"',
            '[System.Environment]::OSVersion.Platform -eq [System.PlatformID]::Win32NT',
            '$pySelector = "-{0}.{1}"',
            'throw "Python lock generation requires exact Python $expectedPython; attempts:',
            "Install .github/requirements/lock-tools.txt into that interpreter.",
            "[switch]$Upgrade",
            'throw "-Check and -Upgrade are mutually exclusive"',
            "Copy-Item -LiteralPath $outputPath -Destination $compileOutput",
            '"--generate-hashes"',
            '"--resolver=backtracking"',
            '"--no-emit-index-url"',
            '"--no-emit-trusted-host"',
            '"--newline=lf"',
            '$arguments += "--upgrade"',
            "SequenceEqual[byte]",
        ):
            self.assertIn(required_symbol, updater)
        self.assertLess(
            updater.index("Copy-Item -LiteralPath $outputPath -Destination $compileOutput"),
            updater.index("& $pythonCommand @pythonPrefixArguments @arguments"),
            "check mode must seed the temporary output before pip-compile resolves",
        )
        self.assertLess(
            updater.index('Command = "python"'),
            updater.index('Command = "py"'),
            "hosted setup-python should remain the first/default interpreter candidate",
        )

        lock_policy = (ROOT / ".github" / "requirements" / "README.md").read_text(
            encoding="utf-8"
        )
        for required_policy in (
            "A newly\npublished package therefore cannot make an unchanged commit fail.",
            "`-Upgrade`\nis the only mode that passes `--upgrade` to pip-tools.",
            "Dependabot intentionally ignores `pip-tools`.",
            "synchronized policy tuple",
            "Every candidate must report\nthe complete version in `.python-version`",
            "An explicit executable or launcher is authoritative",
        ):
            self.assertIn(required_policy, lock_policy)

    def test_merge_group_trigger_pin_rejects_a_branches_filter(self) -> None:
        # sol r2 H1: a merge_group branches filter that excludes master used to pass the substring pin.
        ok = "  merge_group:\n    types: [checks_requested]\n"
        self.assertIsNone(merge_group_trigger_problem(ok))
        for extra in ("    branches: [adversary-never-target]\n", "    branches-ignore: [master]\n"):
            self.assertIsNotNone(merge_group_trigger_problem(ok + extra), extra)
        self.assertIsNotNone(merge_group_trigger_problem("  pull_request:\n"))

    def test_ci_workflow_hardening_is_fail_closed_and_coordination_aware(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        bridge_workflow = (ROOT / ".github" / "workflows" / "factory-bridge.yml").read_text(
            encoding="utf-8"
        )
        trigger_section = workflow[: workflow.index("\npermissions:")]

        self.assertIn(
            "concurrency:\n"
            "  group: tests-${{ github.workflow }}-${{ github.event_name }}-"
            "${{ github.event_name == 'workflow_dispatch' && github.run_id || github.ref }}\n"
            "  cancel-in-progress: ${{ github.event_name != 'workflow_dispatch' }}",
            workflow,
        )
        self.assertIn("  pull_request:\n", trigger_section)
        # Master integration is the merge-group run on the exact master sha (CI-PUSH-MASTER-DEDUP-1).
        self.assertIsNone(merge_group_trigger_problem(trigger_section))
        self.assertNotRegex(
            trigger_section,
            r"(?m)^\s+paths(?:-ignore)?:",
            "required PR and master CI must not be suppressible by path filtering",
        )

        expected_timeouts = {
            "protected-check-route": 10,
            "windows-dispatch-order": 5,
            "repo-hygiene-python-ubuntu-shard": 30,
            "repo-hygiene-python": 5,
            "repo-hygiene-python-windows-shard": 50,
            "repo-hygiene-python-windows-containment": 45,
            "repo-hygiene-python-windows-coordination-heavy": 45,
            "repo-hygiene-python-windows-guardrails-heavy": 45,
            "repo-hygiene-python-windows-slot-heavy": 45,
            "repo-hygiene-python-windows-unittest-heavy": 50,
            "repo-hygiene-python-windows": 5,
            "windows-product-oracles-part": 60,
            "windows-product-oracles": 5,
            "windows-gui-pilot": 60,
            "batch-compile": 30,
        }
        jobs_text = workflow[workflow.index("\njobs:") :]
        # Exact equality on the parsed job-level value, not a substring: a step-level
        # timeout, an expression, or a longer number must not satisfy a job's pin.
        self.assertEqual(workflow_job_timeouts(workflow), expected_timeouts)

        expected_remote_uses = [
            ("actions/checkout", "fbc6f3992d24b796d5a048ff273f7fcc4a7b6c09", "v5"),
            ("actions/setup-python", "ece7cb06caefa5fff74198d8649806c4678c61a1", "v6"),
        ] * 11 + [
            ("actions/upload-artifact", "043fb46d1a93c77aae656e7c1c64a875d1fc6a0a", "v7"),
        ] * 3
        uses_entries = []
        for line in workflow.splitlines():
            match = re.match(r"^\s*(?:-\s+)?uses\s*:\s*(.*?)\s*$", line)
            if not match:
                continue
            raw_target = match.group(1)
            target, comment_separator, version_comment = raw_target.partition(" #")
            uses_entries.append(
                (target.strip().strip("\"'"), version_comment.strip() if comment_separator else "")
            )
        remote_uses = []
        for target, version_comment in uses_entries:
            self.assertFalse(
                target.startswith("docker://"),
                "Docker actions are forbidden absent a separately reviewed digest policy",
            )
            if target.startswith("./"):
                continue
            action, separator, revision = target.partition("@")
            self.assertEqual(separator, "@", f"remote action lacks a revision: {target}")
            self.assertRegex(
                action,
                r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+(?:/[A-Za-z0-9_.-]+)*$",
                f"unrecognized non-local uses target: {target}",
            )
            self.assertRegex(revision, r"^[0-9a-f]{40}$", f"{action} must use a full immutable SHA")
            remote_uses.append((action, revision, version_comment.strip()))
        self.assertEqual(sorted(remote_uses), sorted(expected_remote_uses))

        checkout_revision = "fbc6f3992d24b796d5a048ff273f7fcc4a7b6c09"
        checkout_blocks = re.findall(
            rf"(?m)^\s*- uses: actions/checkout@{checkout_revision} # v5\r?\n"
            r"\s+with:\r?\n"
            r"\s+persist-credentials: false\s*$",
            workflow,
        )
        self.assertEqual(len(checkout_blocks), 11)

        aqt_steps = re.findall(
            r"(?ms)^      - name: Install Qt 6\.10\.2 \+ MinGW 13\.1\r?\n"
            r"        if: needs\.protected-check-route\.outputs\.(?:product|gui) == 'true'\r?\n"
            r"        run: \|\r?\n(.*?)(?=^      - )",
            workflow,
        )
        self.assertEqual(len(aqt_steps), 2, "both Windows jobs require the guarded aqt installer")

        def assert_aqt_install_is_bounded_and_fail_closed(step: str) -> None:
            active_step = "\n".join(line.split("#", 1)[0] for line in step.splitlines())
            self.assertIn('$ErrorActionPreference = "Stop"', active_step)
            self.assertEqual(
                active_step.count("for ($attempt = 1; $attempt -le 3; $attempt++) {"),
                2,
                "Qt and MinGW installs each require exactly three bounded clean retries",
            )
            for required in (
                "if (Test-Path -LiteralPath $qtInstallRoot) { Remove-Item -LiteralPath $qtInstallRoot "
                "-Recurse -Force -ErrorAction Stop }",
                'if (Test-Path -LiteralPath $qtInstallRoot) { throw "Qt retry cleanup did not remove',
                "$qtExit = $LASTEXITCODE",
                "$qtExit -eq 0 -and (Test-Path -LiteralPath $qtQmake -PathType Leaf)",
                'if (-not $qtReady) { throw "aqt Qt install failed',
                "if (Test-Path -LiteralPath $mingwRoot) { Remove-Item -LiteralPath $mingwRoot "
                "-Recurse -Force -ErrorAction Stop }",
                'if (Test-Path -LiteralPath $mingwRoot) { throw "MinGW retry cleanup did not remove',
                "$mingwExit = $LASTEXITCODE",
                "$mingwExit -eq 0 -and (Test-Path -LiteralPath $mingwMake -PathType Leaf) "
                "-and (Test-Path -LiteralPath $mingwGxx -PathType Leaf)",
                'if (-not $mingwReady) { throw "aqt MinGW install failed',
            ):
                self.assertIn(required, active_step)
            self.assertNotRegex(
                active_step,
                r"(?im)^\s*continue-on-error\s*:|\|\|\s*true|set \+e|ErrorAction\s+SilentlyContinue",
            )

        for aqt_step in aqt_steps:
            assert_aqt_install_is_bounded_and_fail_closed(aqt_step)

        representative_aqt_step = aqt_steps[0]
        aqt_falsifiers = (
            representative_aqt_step.replace("$qtExit = $LASTEXITCODE", "# $qtExit = $LASTEXITCODE", 1),
            representative_aqt_step.replace("$attempt -le 3", "$attempt -le 1", 1),
            representative_aqt_step.replace(
                "$qtExit -eq 0 -and (Test-Path -LiteralPath $qtQmake -PathType Leaf)",
                "$qtExit -eq 0",
                1,
            ),
            representative_aqt_step.replace(
                'if (-not $mingwReady) { throw "aqt MinGW install failed',
                'if (-not $mingwReady) { Write-Warning "aqt MinGW install failed',
                1,
            ),
            representative_aqt_step.replace("-ErrorAction Stop", "-ErrorAction SilentlyContinue", 1),
        )
        for falsified_step in aqt_falsifiers:
            with self.assertRaises(AssertionError):
                assert_aqt_install_is_bounded_and_fail_closed(falsified_step)

        repo_start = workflow.index("\n  repo-hygiene-python-ubuntu-shard:")
        product_start = workflow.index("\n  windows-product-oracles-part:")
        repo_job = workflow[repo_start:product_start]
        bridge_job = bridge_workflow[bridge_workflow.index("\n  factory-bridge-regressions:") :]
        self.assertIn("Run coordination and self-healing guardrails", repo_job)
        self.assertIn("tools\\coordination\\test_coordination_guardrails.py", repo_job)
        self.assertIn("tests\\coordination", repo_job)
        self.assertIn("tools\\agent-bridge\\requirements-test.txt", bridge_job)
        self.assertNotRegex(bridge_job, r"pip install [\"']pytest")

        product_job = workflow[product_start : workflow.index("\n  windows-product-oracles:")]
        self.assertIn("    needs: protected-check-route", product_job)
        self.assertIn("    if: ${{ always() && !cancelled() }}", product_job)
        self.assertNotRegex(product_job, r"\n    if: \$\{\{ always\(\) \}\}")
        self.assertIn("needs.protected-check-route.result != 'success'", product_job)
        self.assertIn("if ($head -ne $env:EXPECTED_ROUTE_HEAD)", product_job)
        self.assertIn("ref: ${{ env.EXPECTED_ROUTE_HEAD }}", product_job)
        self.assertIn("Verify exact product checkout binding", product_job)
        self.assertIn("git rev-parse HEAD", product_job)
        self.assertIn("git rev-parse 'HEAD^{tree}'", product_job)
        self.assertIn("product checkout head mismatch", product_job)
        self.assertIn("product checkout tree mismatch", product_job)
        self.assertIn("EXPLICIT_NA_PROVIDER_CONTROL_ONLY", product_job)
        self.assertIn("MANUAL_DISPATCH_RUN_REAL_ORACLES", product_job)
        self.assertIn("outputs.product == 'false'", product_job)
        artifact_step_start = product_job.index("\n      - name: Upload pipeline crash forensics")
        next_step = product_job.find("\n      - ", artifact_step_start + 1)
        artifact_step = product_job[artifact_step_start : next_step if next_step != -1 else len(product_job)]
        self.assertIn(
            "\n        if: always() && needs.protected-check-route.outputs.product == 'true'",
            artifact_step,
        )
        self.assertIn("\n        uses: actions/upload-artifact@", artifact_step)
        self.assertIn("\n          path: |", artifact_step)
        self.assertIn("${{ runner.temp }}\\pipeline-golden-actual.json", artifact_step)

        route_start = workflow.index("\n  protected-check-route:")
        route_job = workflow[route_start:repo_start]
        self.assertIn("tools/repo_hygiene/protected_check_router.py", route_job)
        self.assertIn("fetch-depth: 0", route_job)
        self.assertIn("if-no-files-found: error", route_job)
        self.assertIn("retention-days: 30", route_job)
        self.assertIn("if ('${{ github.event_name }}' -eq 'workflow_dispatch')", route_job)
        self.assertIn("$forceReal = @('--force-real')", route_job)

        # The GUI job alone: slicing to the end of the file would take in Batch Compile, the last job,
        # whose own `always()` is pinned in test_jobs_behind_the_dispatch_gate_depend_on_it_alone.
        gui_job = self._workflow_job(workflow, "windows-gui-pilot")
        self.assertIn("    needs: protected-check-route", gui_job)
        self.assertIn("    if: ${{ always() && !cancelled() }}", gui_job)
        self.assertNotRegex(gui_job, r"\n    if: \$\{\{ always\(\) \}\}")
        self.assertIn("needs.protected-check-route.result != 'success'", gui_job)
        self.assertIn("outputs.gui != 'true'", gui_job)
        self.assertIn("outputs.gui != 'false'", gui_job)
        self.assertIn("outputs.gui == 'false'", gui_job)
        self.assertIn("if ($head -ne $env:EXPECTED_ROUTE_HEAD)", gui_job)
        self.assertIn("ref: ${{ env.EXPECTED_ROUTE_HEAD }}", gui_job)
        self.assertIn("Verify exact GUI checkout binding", gui_job)
        self.assertIn("git rev-parse HEAD", gui_job)
        self.assertIn("git rev-parse 'HEAD^{tree}'", gui_job)
        self.assertIn("GUI checkout head mismatch", gui_job)
        self.assertIn("GUI checkout tree mismatch", gui_job)
        self.assertIn("EXPLICIT_NA_PROVIDER_CONTROL_ONLY", gui_job)
        self.assertIn("MANUAL_DISPATCH_RUN_REAL_ORACLES", gui_job)

        required_display_names = {
            "Repo Hygiene Python (ubuntu-latest)",
            "Repo Hygiene Python (windows-latest)",
            "Batch Compile",
            "Windows Product Oracles",
            "Windows GUI Pilot",
        }
        observed_names = set(re.findall(r"(?m)^    name: (.+)$", jobs_text))
        self.assertTrue(required_display_names.issubset(observed_names))
        self.assertNotIn("Factory Bridge Regressions", observed_names)

        bridge_jobs_text = bridge_workflow[bridge_workflow.index("\njobs:") :]
        bridge_job_matches = list(re.finditer(r"(?m)^  ([a-z0-9-]+):\r?$", bridge_jobs_text))
        self.assertEqual({match.group(1) for match in bridge_job_matches}, {"factory-bridge-regressions"})
        self.assertIn("    timeout-minutes: 45", bridge_jobs_text)
        self.assertIn("Factory Bridge Regressions", bridge_jobs_text)
        self.assertNotRegex(bridge_workflow, r"(?im)^\s*continue-on-error\s*:")
        self.assertIn("  pull_request:\n", bridge_workflow[: bridge_workflow.index("\npermissions:")])

    def _workflow_job(self, workflow: str, job_id: str) -> str:
        jobs_text = workflow[workflow.index("\njobs:") :]
        match = re.search(rf"(?m)^  {re.escape(job_id)}:\r?$", jobs_text)
        assert match is not None, job_id
        following = re.search(r"(?m)^  [a-z0-9-]+:\r?$", jobs_text[match.end() :])
        end = match.end() + following.start() if following else len(jobs_text)
        return jobs_text[match.start() : end]

    def test_hygiene_checks_are_sharded_behind_the_required_names(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")

        # `always()` alone on an aggregator: `!cancelled()` would condition-skip a required
        # check on a run cancel, and GitHub treats a skipped required check as satisfied.
        self.assertNotRegex(workflow, r"(?im)^\s*continue-on-error\s*:")
        for os_name, shard_id, aggregator_id in (
            ("windows", "repo-hygiene-python-windows-shard", "repo-hygiene-python-windows"),
            ("ubuntu", "repo-hygiene-python-ubuntu-shard", "repo-hygiene-python"),
        ):
            with self.subTest(os=os_name):
                shard_job = self._workflow_job(workflow, shard_id)
                aggregator = self._workflow_job(workflow, aggregator_id)

                # The branch-protection context survives, run by an aggregator that needs every shard.
                self.assertIn(
                    f"    name: Repo Hygiene Python ({os_name}-latest)\n", aggregator.replace("\r\n", "\n")
                )
                if os_name == "windows":
                    # The lane containment job gates the same required check as the shards.
                    self.assertIn(
                        f"    needs: [{shard_id}, repo-hygiene-python-windows-containment, "
                        "repo-hygiene-python-windows-coordination-heavy, "
                        "repo-hygiene-python-windows-guardrails-heavy, "
                        "repo-hygiene-python-windows-slot-heavy, "
                        "repo-hygiene-python-windows-unittest-heavy]",
                        aggregator,
                    )
                    # And the heavy guardrails job (CI-SHARD8-GUARDRAILS-COST-2 r2).
                    self.assertIn("needs.repo-hygiene-python-windows-guardrails-heavy.result", aggregator)
                    self.assertIn('test "$GUARDRAILS_HEAVY_RESULT" = "success"', aggregator)
                    self.assertIn("needs.repo-hygiene-python-windows-containment.result", aggregator)
                    self.assertIn('test "$CONTAINMENT_RESULT" = "success"', aggregator)
                    # So does the heavy coordination job.
                    self.assertIn("needs.repo-hygiene-python-windows-coordination-heavy.result", aggregator)
                    self.assertIn('test "$HEAVY_RESULT" = "success"', aggregator)
                    # And the unittest heavy job (CI-WINDOWS-UNITTEST-SHARD-8-1).
                    self.assertIn("needs.repo-hygiene-python-windows-unittest-heavy.result", aggregator)
                    self.assertIn('test "$UNITTEST_HEAVY_RESULT" = "success"', aggregator)
                    # And the heavy slot job (CI-TESTS-WALL-TIME-1).
                    self.assertIn("needs.repo-hygiene-python-windows-slot-heavy.result", aggregator)
                    self.assertIn('test "$SLOT_HEAVY_RESULT" = "success"', aggregator)
                else:
                    self.assertIn(f"    needs: {shard_id}", aggregator)
                self.assertIn(f"needs.{shard_id}.result", aggregator)
                self.assertIn('test "$SHARDS_RESULT" = "success"', aggregator)
                self.assertIn("    if: ${{ always() }}", aggregator.replace("\r\n", "\n"))
                self.assertNotIn("cancelled()", re.sub(r"(?m)^\s*#.*$", "", aggregator))

                # Shard count is bound three ways: the matrix, the shard name, and `--of`.
                matrix = re.search(r"(?m)^        shard: \[([0-9, ]+)\]\r?$", shard_job)
                self.assertIsNotNone(matrix)
                shard_numbers = [int(part) for part in matrix.group(1).split(",")]
                self.assertEqual(shard_numbers, list(range(1, len(shard_numbers) + 1)))
                self.assertIn(f"{os_name} shard ${{{{ matrix.shard }}}}/{len(shard_numbers)}", shard_job)
                unittest_shards = {
                    int(n)
                    for n in re.findall(rf"ci_unittest_shard --profile {os_name} --of (\d+)", shard_job)
                }
                self.assertEqual(len(unittest_shards), 1)
                (of,) = unittest_shards
                # shards 1..of run the unittest slices, the last shard runs the tail steps.
                self.assertEqual(len(shard_numbers), of + 1)
                self.assertIn(f"        if: matrix.shard <= {of}\n", shard_job.replace("\r\n", "\n"))
                # Each unittest leg must run its own slice: a hard-coded index would run one slice
                # several times while `--verify-partition` (which proves collection) stays green.
                self.assertIn(
                    f"ci_unittest_shard --profile {os_name} --of {of} --shard ${{{{ matrix.shard }}}}",
                    shard_job,
                )
                self.assertNotRegex(shard_job, r"--shard\s+(?!\$\{\{ matrix\.shard \}\})")
                self.assertIn(f"--profile {os_name} --of {of} --verify-partition", shard_job)
                self.assertIn(f"- name: Run repo hygiene unittest shard ${{{{ matrix.shard }}}}/{of}", shard_job)
                tail = shard_job[shard_job.index("- name: Run repo hygiene tail steps") :]
                self.assertIn(f"if: matrix.shard == {of + 1}", tail.split("\n      - ")[0])
                for command in (
                    "tools.release.test_release_evidence",
                    "tools.gates.test_output_budget",
                    "pipeline_golden_provenance",
                    "vendored_native_payloads",
                    "hygiene.py --repo-root . verify-policy",
                    "check_pinned_tokens.py",
                    "k9_witness tree HEAD",
                ):
                    self.assertIn(command, shard_job)
        # The windows-only steps stay on the tail shard.
        windows_shard = self._workflow_job(workflow, "repo-hygiene-python-windows-shard")
        windows_tail = len(re.findall(r"(?m)^        shard: \[([0-9, ]+)\]", windows_shard)[0].split(","))
        for step in (
            "Run coordination and self-healing guardrails",
            "Run demote-factory-bridge refusal-path tests",
            "Verify generated Python dependency locks",
        ):
            block = windows_shard[windows_shard.index(f"- name: {step}") :].split("\n      - ")[0]
            self.assertIn(f"if: matrix.shard == {windows_tail}", block)

    def test_lane_containment_runs_in_exactly_one_windows_job(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        containment_id = "repo-hygiene-python-windows-containment"
        containment_path = "tests\\coordination\\test_lane_containment.py"
        shard_job = self._workflow_job(workflow, "repo-hygiene-python-windows-shard")
        containment_job = self._workflow_job(workflow, containment_id)

        def strip_comments(text: str) -> str:
            return re.sub(r"(?m)^\s*#.*$", "", text)

        # Shard 8 ignores exactly the file the containment job runs.
        heavy_paths = [
            "tests\\coordination\\test_doctrine_outbox.py",
            "tests\\coordination\\test_doctrine_outbox_concerns.py",
            "tests\\coordination\\test_doctrine_outbox_hooks.py",
            "tests\\coordination\\test_retire_lane_worktree.py",
        ]
        # ...plus test_build_guard.py, which the heavy guardrails job runs (CI-SHARD8-GUARDRAILS-COST-2 r2).
        self.assertEqual(
            re.findall(r"--ignore=(\S+)", strip_comments(shard_job)),
            [containment_path, *heavy_paths, "tests\\coordination\\test_build_guard.py", *SLOT_HEAVY_PATHS],
        )
        self.assertEqual(re.findall(r"pytest (\S+)", strip_comments(containment_job)), [containment_path])

        # Exactly one job collects the file: it is named as a run target, or its directory is
        # a run target and it is not ignored.
        jobs_text = workflow[workflow.index("\njobs:") :]
        job_ids = re.findall(r"(?m)^  ([a-z0-9-]+):\r?$", jobs_text)
        self.assertIn(containment_id, job_ids)
        collectors = []
        for job_id in job_ids:
            tokens = strip_comments(self._workflow_job(workflow, job_id)).replace("`", " ").split()
            ignored = f"--ignore={containment_path}" in tokens
            if containment_path in tokens or ("tests\\coordination" in tokens and not ignored):
                collectors.append(job_id)
        self.assertEqual(collectors, [containment_id])

        # Same setup as a shard: the pinned checkout and setup-python SHAs and the same
        # requirement files, byte for byte, up to the job's own work.
        def setup_steps(job: str, first_own_step: str) -> str:
            return job[job.index("      - uses: actions/checkout@") : job.index(first_own_step)]

        self.assertEqual(
            setup_steps(containment_job, "      - name: Run lane containment tests"),
            setup_steps(shard_job, "      - name: Prove the unittest shards cover every discovered test"),
        )
        # Any other condition would let the job skip, and the aggregate would then be the only guard.
        self.assertEqual(re.findall(r"(?m)^    if:.*$", strip_comments(containment_job)), [DISPATCH_ORDER_IF])

    def _assert_pytest_commands_unfiltered(self, tokens: list[str], expected_count: int) -> None:
        pytest_indices = [i for i, t in enumerate(tokens) if t == "pytest"]
        self.assertEqual(len(pytest_indices), expected_count)
        for idx in pytest_indices:
            step_end = next(
                (i for i in range(idx + 1, len(tokens) - 1) if tokens[i] == "-" and tokens[i + 1] == "name:"),
                len(tokens),
            )
            command = tokens[idx + 1 : step_end]
            for narrowing in ("--ignore", "--deselect", "--ignore-glob", "-k", "-m"):
                self.assertFalse(any(t.startswith(narrowing) for t in command), narrowing)

    def test_heavy_coordination_files_run_in_exactly_one_windows_job(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        heavy_id = "repo-hygiene-python-windows-coordination-heavy"
        heavy_paths = [
            "tests\\coordination\\test_doctrine_outbox.py",
            "tests\\coordination\\test_doctrine_outbox_concerns.py",
            "tests\\coordination\\test_doctrine_outbox_hooks.py",
            "tests\\coordination\\test_retire_lane_worktree.py",
        ]
        shard_job = self._workflow_job(workflow, "repo-hygiene-python-windows-shard")
        heavy_job = self._workflow_job(workflow, heavy_id)

        def strip_comments(text: str) -> str:
            return re.sub(r"(?m)^\s*#.*$", "", text)

        # The heavy job runs exactly the four files shard 8 ignores, split across two literal pytest steps.
        heavy_tokens = strip_comments(heavy_job).replace("`", " ").split()
        self.assertEqual([t for t in heavy_tokens if t.startswith("tests\\")], heavy_paths)
        self._assert_pytest_commands_unfiltered(heavy_tokens, expected_count=2)
        self.assertNotIn("--ignore", " ".join(heavy_tokens))
        for path in heavy_paths:
            self.assertIn(f"--ignore={path}", strip_comments(shard_job).replace("`", " ").split())

        # Each file is collected by exactly one job: named as a run target, or its directory is a
        # run target and it is not ignored in that job.
        jobs_text = workflow[workflow.index("\njobs:") :]
        job_ids = re.findall(r"(?m)^  ([a-z0-9-]+):\r?$", jobs_text)
        self.assertIn(heavy_id, job_ids)
        for path in heavy_paths:
            with self.subTest(path=path):
                collectors = []
                for job_id in job_ids:
                    tokens = strip_comments(self._workflow_job(workflow, job_id)).replace("`", " ").split()
                    ignored = f"--ignore={path}" in tokens
                    if path in tokens or ("tests\\coordination" in tokens and not ignored):
                        collectors.append(job_id)
                self.assertEqual(collectors, [heavy_id])

        # Same setup as a shard, byte for byte, up to the job's own work.
        def setup_steps(job: str, first_own_step: str) -> str:
            return job[job.index("      - uses: actions/checkout@") : job.index(first_own_step)]

        self.assertEqual(
            setup_steps(heavy_job, "      - name: Run heavy coordination tests"),
            setup_steps(shard_job, "      - name: Prove the unittest shards cover every discovered test"),
        )
        # Any other condition would let the job skip, and the aggregate would then be the only guard.
        self.assertEqual(re.findall(r"(?m)^    if:.*$", strip_comments(heavy_job)), [DISPATCH_ORDER_IF])

    def test_jobs_behind_the_dispatch_gate_depend_on_it_alone(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        jobs_text = workflow[workflow.index("\njobs:") :]
        gated = []
        for job_id in re.findall(r"(?m)^  ([a-z0-9-]+):$", jobs_text):
            header = self._workflow_job(workflow, job_id).split("\n    steps:", 1)[0]
            header = re.sub(r"(?m)^[ \t]*#.*$", "", header)
            if re.search(r"(?m)^    needs:.*\bwindows-dispatch-order\b", header):
                gated.append(job_id)
                with self.subTest(job=job_id):
                    self.assertRegex(header, r"(?m)^    needs: windows-dispatch-order$")
                    if job_id in DISPATCH_ORDER_REQUIRED_JOBS:
                        # A required context must never be skipped: it runs under `always()` and its
                        # first step fails unless the gate succeeded (the cancelled-run and gate-failure
                        # inputs both end red, never condition-skipped).
                        self.assertEqual(re.findall(r"(?m)^    if:.*$", header), [DISPATCH_ORDER_ALWAYS_IF])
                        steps = self._workflow_job(workflow, job_id).split("\n    steps:\n", 1)[1]
                        first_step = re.sub(r"(?m)^[ \t]*#.*$", "", ("\n" + steps).split("\n      - ")[1])
                        self.assertIn("DISPATCH_RESULT: ${{ needs.windows-dispatch-order.result }}", first_step)
                        self.assertIn("if ($env:DISPATCH_RESULT -ne 'success') { throw", first_step)
                        # The guard must run unconditionally and its failure must stand (adversary r4 A2).
                        self.assertNotRegex(first_step, r"(?m)^[ \t]+[\"']?(?:if|continue-on-error)[\"']?[ \t]*:")
                    else:
                        self.assertEqual(re.findall(r"(?m)^    if:.*$", header), [DISPATCH_ORDER_IF])
        self.assertEqual(sorted(gated), sorted(DISPATCH_ORDER_JOBS + DISPATCH_ORDER_REQUIRED_JOBS))
        gate = self._workflow_job(workflow, "windows-dispatch-order")
        self.assertIn("    needs: protected-check-route\n    if: ${{ always() }}\n", gate)
        self.assertNotIn(
            "\n      - uses:",
            gate,
            "the gate checks out and installs nothing, so only an infrastructure failure can fail it",
        )

    def test_no_required_context_can_be_condition_skipped(self) -> None:
        # CI-TESTS-WALL-TIME-1 r4 B1 and its sibling sweep: GitHub counts a skipped required check as
        # passing, so each of the five required contexts needs no `if:`, or `always()` plus a first step
        # that throws when its upstream did not succeed.
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        self.assertEqual(required_context_skip_problems(workflow), [])

        # The shape r3 shipped, built from the real file: Batch Compile behind the gate, skippable.
        skippable = workflow.replace(
            "    needs: windows-dispatch-order\n    if: ${{ always() }}\n    runs-on: windows-latest\n    timeout-minutes: 30",
            "    needs: windows-dispatch-order\n    if: ${{ !cancelled() && needs.windows-dispatch-order.result == 'success' }}\n"
            "    runs-on: windows-latest\n    timeout-minutes: 30",
        )
        self.assertNotEqual(skippable, workflow)
        problems = required_context_skip_problems(skippable)
        self.assertEqual(len(problems), 1, problems)
        self.assertIn("Batch Compile (batch-compile)", problems[0])

        # `always()` without the first-step throw is the same hole.
        no_first_step = workflow.replace(
            "if ($env:DISPATCH_RESULT -ne 'success') { throw", "if ($env:DISPATCH_RESULT -eq 'never') { Write-Output"
        )
        self.assertNotEqual(no_first_step, workflow)
        problems = required_context_skip_problems(no_first_step)
        self.assertTrue(problems and all("Batch Compile (batch-compile)" in p for p in problems), problems)

        # adversary r4 A1: a missing `if:` (the implicit success() skips it behind a failed gate), a quoted
        # `"if":` key, and a constant-false condition are all skippable.
        always_line = "    needs: windows-dispatch-order\n    if: ${{ always() }}\n    runs-on: windows-latest\n    timeout-minutes: 30"
        for label, replacement in (
            ("no if", "    needs: windows-dispatch-order\n    runs-on: windows-latest\n    timeout-minutes: 30"),
            ("quoted false", '    needs: windows-dispatch-order\n    "if": ${{ false }}\n    runs-on: windows-latest\n    timeout-minutes: 30'),
            ("plain false", "    needs: windows-dispatch-order\n    if: ${{ false }}\n    runs-on: windows-latest\n    timeout-minutes: 30"),
        ):
            with self.subTest(mutant=label):
                mutated = workflow.replace(always_line, replacement)
                self.assertNotEqual(mutated, workflow)
                found = required_context_skip_problems(mutated)
                self.assertTrue(found and all("Batch Compile (batch-compile)" in f for f in found), found)
        # adversary r4 A2: a guard step that can itself be skipped or ignored does not guard.
        guard = "      - name: Require the Windows dispatch gate to have succeeded\n"
        for label, extra in (
            ("step if false", "        if: ${{ false }}\n"),
            ("quoted step if", '        "if": ${{ false }}\n'),
            ("continue-on-error", "        continue-on-error: true\n"),
        ):
            with self.subTest(mutant=label):
                self.assertIn(guard, workflow)
                mutated = workflow.replace(guard, guard + extra)
                found = required_context_skip_problems(mutated)
                self.assertTrue(found and all("Batch Compile (batch-compile)" in f for f in found), found)

        # adversary r4 (second pass) A1: the guard keeps its throw text but cannot fire.
        write_line = '          Write-Output "windows dispatch gate result: $env:DISPATCH_RESULT"\n'
        throw_line = "          if ($env:DISPATCH_RESULT -ne 'success') { throw"
        for label, old, new in (
            ("exit before the guard", write_line, "          exit 0\n" + write_line),
            ("overwrite the result", throw_line, "          $env:DISPATCH_RESULT = 'success'\n" + throw_line),
            ("a second command", throw_line, "          Start-Sleep -Seconds 1\n" + throw_line),
            ("a chained command", write_line, write_line.replace('"\n', '" ; exit 0\n')),
        ):
            with self.subTest(mutant=label):
                self.assertIn(old, workflow)
                found = required_context_skip_problems(workflow.replace(old, new, 1))
                self.assertTrue(found and all("Batch Compile (batch-compile)" in f for f in found), found)
        # adversary r4 pass 7 A1 and A2: what the guard runs under, and expression text in a print line.
        compile_job = self._workflow_job(workflow, "batch-compile")
        shell_line = "        shell: " + ALLOWED_GUARD_JOB_SHELL + "\n"
        self.assertIn(shell_line, compile_job)
        for label, mutated_job in (
            (
                "defaults shell exits first",
                compile_job.replace(shell_line, "        shell: pwsh -NoLogo -NoProfile -NonInteractive -Command \"exit 0; # {0}\"\n"),
            ),
            ("defaults working-directory", compile_job.replace(shell_line, shell_line + "        working-directory: x\n")),
            ("job env BASH_ENV", compile_job.replace("      QT_VERSION: 6.10.2\n", "      QT_VERSION: 6.10.2\n      BASH_ENV: x\n", 1)),
            (
                "print line carries an expression",
                compile_job.replace(write_line, '          Write-Output "${{ github.event_name }}"\n' + write_line),
            ),
            (
                "print line carries another variable",
                compile_job.replace(write_line, '          Write-Output "$env:OTHER"\n' + write_line),
            ),
            (
                "block-style needs",
                compile_job.replace("    needs: windows-dispatch-order\n", "    needs:\n      - windows-dispatch-order\n", 1),
            ),
        ):
            with self.subTest(mutant=label):
                self.assertNotEqual(mutated_job, compile_job)
                found = required_context_skip_problems(workflow.replace(compile_job, mutated_job))
                self.assertTrue(found and all("Batch Compile (batch-compile)" in f for f in found), found)
        with self.subTest(mutant="top-level env"):
            self.assertIn("\njobs:\n", workflow)
            found = required_context_skip_problems(workflow.replace("\njobs:\n", "\nenv:\n  BASH_ENV: x\n\njobs:\n", 1))
            self.assertTrue(found and all("top-level" in f for f in found), found)
        with self.subTest(mutant="top-level defaults"):
            found = required_context_skip_problems(
                workflow.replace("\njobs:\n", '\ndefaults:\n  run:\n    shell: bash -c "exit 0" {0}\n\njobs:\n', 1)
            )
            self.assertTrue(found and all("top-level" in f for f in found), found)
        # A print line ahead of the assertion is harmless and stays accepted.
        harmless = workflow.replace(throw_line, '          Write-Output "extra"\n' + throw_line, 1)
        self.assertNotEqual(harmless, workflow)
        self.assertEqual(required_context_skip_problems(harmless), [])
        # adversary r4 (second pass) A2: every guard step of an aggregate must be one that cannot be skipped.
        for label, old, new in (
            (
                "later guard if false",
                "      - name: Require the heavy slot job to have passed\n",
                "      - name: Require the heavy slot job to have passed\n        if: ${{ false }}\n",
            ),
            (
                "later guard exit 0",
                '          echo "windows slot heavy result: $SLOT_HEAVY_RESULT"\n',
                '          exit 0\n          echo "windows slot heavy result: $SLOT_HEAVY_RESULT"\n',
            ),
            (
                "later guard shell override",
                "      - name: Require the heavy unittest job to have passed\n",
                "      - name: Require the heavy unittest job to have passed\n        shell: python {0}\n",
            ),
            (
                "ubuntu guard continue-on-error",
                "      - name: Require every ubuntu shard to have passed\n",
                "      - name: Require every ubuntu shard to have passed\n        continue-on-error: true\n",
            ),
            (
                "guard no longer reads the needs result",
                "          SLOT_HEAVY_RESULT: ${{ needs.repo-hygiene-python-windows-slot-heavy.result }}\n",
                "          SLOT_HEAVY_RESULT: success\n",
            ),
        ):
            with self.subTest(mutant=label):
                self.assertIn(old, workflow)
                found = required_context_skip_problems(workflow.replace(old, new, 1))
                self.assertGreaterEqual(len(found), 1, label)
                self.assertTrue(all("Repo Hygiene Python" in f for f in found), found)

        # The same hole on the other required contexts is found too, not only on Batch Compile.
        for job_id, name in (
            ("repo-hygiene-python", "Repo Hygiene Python (ubuntu-latest)"),
            ("repo-hygiene-python-windows", "Repo Hygiene Python (windows-latest)"),
            ("windows-product-oracles", "Windows Product Oracles"),
        ):
            with self.subTest(job=job_id):
                job = self._workflow_job(workflow, job_id)
                self.assertIn("\n    if: ${{ always() }}\n", job)
                mutated = workflow.replace(job, job.replace("\n    if: ${{ always() }}\n", "\n    if: ${{ !cancelled() }}\n"))
                self.assertNotEqual(mutated, workflow)
                found = required_context_skip_problems(mutated)
                self.assertEqual(len(found), 1, found)
                self.assertIn(name, found[0])
        gui = self._workflow_job(workflow, "windows-gui-pilot")
        self.assertIn("\n    if: ${{ always() && !cancelled() }}\n", gui)
        self.assertEqual(
            len(required_context_skip_problems(workflow.replace(gui, gui.replace("always() && !cancelled()", "!cancelled()")))), 1
        )
        # A renamed or removed required job is a problem, not a silent pass.
        self.assertEqual(
            required_context_skip_problems(workflow.replace("    name: Batch Compile\n", "    name: Batch Build\n")),
            ["Batch Compile: no job carries this name"],
        )

    def test_required_guard_step_check_has_no_catastrophic_backtracking(self) -> None:
        # CI-TESTS-WALL-TIME-1 r5 (CodeQL alert at test_repo_hygiene.py:331, "Inefficient regular expression"):
        # the step-shape check once ran `(?:          [^\n]*\n?)+$` over the run body, where the indent and the
        # `[^\n]*` that follows it both match spaces, so a long whitespace line that fails to match at the end
        # has exponentially many ways to split. The witness is CodeQL's: the prefix `name / env / blank line /
        # run: |` and then many repetitions of ten spaces. It runs in a child process so a regression times out
        # instead of hanging the suite.
        script = (
            "import json, sys, time\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "from tools.repo_hygiene.test_repo_hygiene import required_guard_step_problem\n"
            "n = int(sys.argv[2])\n"
            "witness = 'name: x\\n        env:\\n          \\n        run: |\\n' + ' ' * (10 * (n + 1)) + '\\n       stray'\n"
            "valid = ('name: x\\n        env:\\n          GATE_RESULT: ${{ needs.some-job.result }}\\n'\n"
            "         '        run: |\\n          echo \"gate: $GATE_RESULT\"\\n' + ' ' * (10 * n) + '\\n'\n"
            "         '          test \"$GATE_RESULT\" = \"success\"')\n"
            "out = {}\n"
            "for label, step in (('witness', witness), ('valid', valid)):\n"
            "    started = time.perf_counter()\n"
            "    result = required_guard_step_problem(step)\n"
            "    out[label] = [time.perf_counter() - started, list(result)]\n"
            "print(json.dumps(out))\n"
        )
        for n in (20, 40, 80):
            with self.subTest(repetitions=n):
                try:
                    done = subprocess.run(
                        [sys.executable, "-c", script, str(ROOT), str(n)],
                        capture_output=True,
                        text=True,
                        timeout=15,
                        cwd=str(ROOT),
                    )
                except subprocess.TimeoutExpired:
                    self.fail(f"required_guard_step_problem did not return within 15 s for {n} repetitions of ten spaces")
                self.assertEqual(done.returncode, 0, done.stderr)
                timings = json.loads(done.stdout.strip().splitlines()[-1])
                for label, (elapsed, _) in timings.items():
                    self.assertLess(elapsed, 0.5, f"{label} took {elapsed:.2f} s at {n} repetitions")
                # The verdicts the YAML shape requires: a run body whose last line is not indented like the
                # rest is not the name / env / run shape, and a plain whitespace line inside run is harmless.
                self.assertEqual(timings["witness"][1], [None, "is not the name / env / run shape"])
                self.assertEqual(timings["valid"][1], ["some-job", None])

    def test_required_context_checker_refuses_what_it_cannot_read(self) -> None:
        # CI-TESTS-WALL-TIME-1 r5, adversary pass 8 (A2, A3, the A1 backslash sibling) and its sibling sweep.
        # The checker reads the workflow as text, so a YAML spelling it does not read must be refused, not
        # skipped over. r6 narrowed this card: the `*_RESULT` naming rule (pass 8 A1) and the pass 9
        # env-depth, root-keys-after-jobs and whole-command pins moved to CI-HYGIENE-PYTEST-RUN-PIN-1.
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        self.assertEqual(required_context_skip_problems(workflow), [])
        compile_job = self._workflow_job(workflow, "batch-compile")
        shell_line = "        shell: " + ALLOWED_GUARD_JOB_SHELL + "\n"
        always_pair = "    needs: windows-dispatch-order\n    if: ${{ always() }}\n"
        self.assertIn(always_pair, compile_job)
        self.assertIn(shell_line, compile_job)
        slot_binding = "          SLOT_HEAVY_RESULT: ${{ needs.repo-hygiene-python-windows-slot-heavy.result }}\n"
        slot_body = '          echo "windows slot heavy result: $SLOT_HEAVY_RESULT"\n          test "$SLOT_HEAVY_RESULT" = "success"\n'
        self.assertIn(slot_binding + "        run: |\n" + slot_body, workflow)
        # (label, the text to replace, its replacement, a substring every reported problem must carry)
        mutants = (
            (
                "A2 escaped needs and if keys",
                compile_job,
                compile_job.replace(always_pair, '    "ne\\u0065ds": windows-dispatch-order\n    "i\\u0066": ${{ false }}\n'),
                "Batch Compile (batch-compile)",
            ),
            (
                "A2 single-quoted if key",
                compile_job,
                compile_job.replace(always_pair, "    needs: windows-dispatch-order\n    'if': ${{ false }}\n"),
                "Batch Compile (batch-compile)",
            ),
            (
                "A2 complex key",
                compile_job,
                compile_job.replace(always_pair, "    needs: windows-dispatch-order\n    ? if\n    : ${{ false }}\n"),
                "Batch Compile (batch-compile)",
            ),
            (
                "A2 escaped shell key in job defaults",
                compile_job,
                compile_job.replace(shell_line, '        "sh\\u0065ll": pwsh -Command "exit 0; # {0}"\n'),
                "Batch Compile (batch-compile)",
            ),
            (
                "A2 escaped top-level defaults key",
                workflow,
                workflow.replace("\njobs:\n", '\n"def\\u0061ults":\n  run:\n    shell: bash -c "exit 0" {0}\n\njobs:\n', 1),
                "top-level",
            ),
            (
                "A3 quoted job env key",
                compile_job,
                compile_job.replace("      QT_VERSION: 6.10.2\n", '      QT_VERSION: 6.10.2\n      "BASH_ENV": x\n', 1),
                "Batch Compile (batch-compile)",
            ),
            (
                "A3 job env key after a blank line",
                compile_job,
                compile_job.replace("      QT_VERSION: 6.10.2\n", "      QT_VERSION: 6.10.2\n\n      BASH_ENV: x\n", 1),
                "Batch Compile (batch-compile)",
            ),
            (
                "A1 sibling: a backslash swallows the assertion into the print string",
                workflow,
                workflow.replace(
                    slot_binding + "        run: |\n" + slot_body,
                    slot_binding + "        run: |\n"
                    '          echo "windows slot heavy result: \\"\n          test "$SLOT_HEAVY_RESULT" = "success"\n',
                ),
                "Repo Hygiene Python",
            ),
        )
        for label, old, new, carries in mutants:
            with self.subTest(mutant=label):
                self.assertNotEqual(old, new)
                found = required_context_skip_problems(workflow.replace(old, new, 1) if old is not workflow else new)
                self.assertTrue(found and all(carries in f for f in found), found)

    def test_route_validators_name_only_the_provider_only_reason(self) -> None:
        # CI-TESTS-WALL-TIME-1 r4 N1: the tooling-only N/A route is gone, so the validators' error text
        # must describe the one reason they accept.
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        self.assertNotIn("non-product reason", workflow)
        for label in ("product", "GUI"):
            with self.subTest(route=label):
                self.assertIn(
                    f"if ($route -eq 'false' -and $reason -ne 'EXPLICIT_NA_PROVIDER_CONTROL_ONLY') {{\n"
                    f'            throw "{label} N/A lacks the exact provider-only reason"\n',
                    workflow,
                )

    def test_heavy_slot_files_run_in_exactly_one_windows_job(self) -> None:
        # CI-TESTS-WALL-TIME-1: the three slowest files of shard 8's guardrails step.
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        slot_id = "repo-hygiene-python-windows-slot-heavy"
        shard_job = self._workflow_job(workflow, "repo-hygiene-python-windows-shard")
        slot_job = self._workflow_job(workflow, slot_id)

        def strip_comments(text: str) -> str:
            return re.sub(r"(?m)^\s*#.*$", "", text)

        tokens = strip_comments(slot_job).replace("`", " ").split()
        self.assertEqual([t for t in tokens if t.startswith(("tests\\", "tools\\"))], SLOT_HEAVY_PATHS)
        self._assert_pytest_commands_unfiltered(tokens, expected_count=1)
        shard_tokens = strip_comments(shard_job).replace("`", " ").split()
        for path in SLOT_HEAVY_PATHS:
            self.assertIn(f"--ignore={path}", shard_tokens)

        jobs_text = workflow[workflow.index("\njobs:") :]
        job_ids = re.findall(r"(?m)^  ([a-z0-9-]+):\r?$", jobs_text)
        for path in SLOT_HEAVY_PATHS:
            with self.subTest(path=path):
                collectors = []
                for job_id in job_ids:
                    job_tokens = strip_comments(self._workflow_job(workflow, job_id)).replace("`", " ").split()
                    ignored = f"--ignore={path}" in job_tokens
                    directory = path.rsplit("\\", 1)[0]
                    if path in job_tokens or (directory in job_tokens and not ignored):
                        collectors.append(job_id)
                self.assertEqual(collectors, [slot_id])

        def setup_steps(job: str, first_own_step: str) -> str:
            return job[job.index("      - uses: actions/checkout@") : job.index(first_own_step)]

        self.assertEqual(
            setup_steps(slot_job, "      - name: Run heavy slot and dirty-save tests"),
            setup_steps(shard_job, "      - name: Prove the unittest shards cover every discovered test"),
        )
        self.assertEqual(re.findall(r"(?m)^\s+if:.*$", strip_comments(slot_job)), [DISPATCH_ORDER_IF])

    def test_heavy_guardrail_files_run_in_exactly_one_windows_job(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        guardrails_id = "repo-hygiene-python-windows-guardrails-heavy"
        guardrails_paths = [
            "tools\\coordination\\test_coordination_guardrails.py",
            "tests\\coordination\\test_build_guard.py",
        ]
        shard_job = self._workflow_job(workflow, "repo-hygiene-python-windows-shard")
        guardrails_job = self._workflow_job(workflow, guardrails_id)

        def strip_comments(text: str) -> str:
            return re.sub(r"(?m)^\s*#.*$", "", text)

        # The job runs exactly these two files as literal targets across two matrix pytest steps, with no filter.
        tokens = strip_comments(guardrails_job).replace("`", " ").split()
        self.assertEqual([t for t in tokens if t.startswith(("tests\\", "tools\\"))], guardrails_paths)
        self._assert_pytest_commands_unfiltered(tokens, expected_count=2)

        # Shard 8 gave up exactly these two: the first is no longer a target, the second is ignored.
        shard_tokens = strip_comments(shard_job).replace("`", " ").split()
        self.assertNotIn(guardrails_paths[0], shard_tokens)
        self.assertIn(f"--ignore={guardrails_paths[1]}", shard_tokens)

        # Each file is collected by exactly one job: named as a run target, or its directory is a
        # run target and it is not ignored in that job.
        jobs_text = workflow[workflow.index("\njobs:") :]
        job_ids = re.findall(r"(?m)^  ([a-z0-9-]+):\r?$", jobs_text)
        self.assertIn(guardrails_id, job_ids)
        for path in guardrails_paths:
            with self.subTest(path=path):
                collectors = []
                for job_id in job_ids:
                    job_tokens = strip_comments(self._workflow_job(workflow, job_id)).replace("`", " ").split()
                    ignored = f"--ignore={path}" in job_tokens
                    directory = path.rsplit("\\", 1)[0]
                    if path in job_tokens or (directory in job_tokens and not ignored):
                        collectors.append(job_id)
                self.assertEqual(collectors, [guardrails_id])

        # Same setup as a shard, byte for byte, up to the job's own work.
        def setup_steps(job: str, first_own_step: str) -> str:
            return job[job.index("      - uses: actions/checkout@") : job.index(first_own_step)]

        self.assertEqual(
            setup_steps(guardrails_job, "      - name: Run heavy guardrail tests"),
            setup_steps(shard_job, "      - name: Prove the unittest shards cover every discovered test"),
        )
        # Any other condition would let the job skip, and the aggregate would then be the only guard.
        self.assertEqual(re.findall(r"(?m)^    if:.*$", strip_comments(guardrails_job)), [DISPATCH_ORDER_IF])

    def test_pytest_step_narrowing_check_catches_flags_after_quiet(self) -> None:
        base_tokens = (
            "- name: part1 run: python -m pytest a.py -q "
            "- name: part2 run: python -m pytest b.py -q"
        ).split()
        self._assert_pytest_commands_unfiltered(base_tokens, expected_count=2)
        after_part1_q = base_tokens.index("-q") + 1
        for flag in ("-k", "-kfoo", "-m", "-m=slow", "--ignore=foo"):
            with self.subTest(part=1, flag=flag):
                mutated = base_tokens[:after_part1_q] + [flag] + base_tokens[after_part1_q:]
                with self.assertRaises(AssertionError):
                    self._assert_pytest_commands_unfiltered(mutated, expected_count=2)
            with self.subTest(part=2, flag=flag):
                mutated = base_tokens + [flag]
                with self.assertRaises(AssertionError):
                    self._assert_pytest_commands_unfiltered(mutated, expected_count=2)

    def test_shard_8_guardrails_step_keeps_its_remaining_paths(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        shard_job = self._workflow_job(workflow, "repo-hygiene-python-windows-shard")
        block = shard_job[shard_job.index("- name: Run coordination and self-healing guardrails") :].split(
            "\n      - "
        )[0]
        tokens = block.replace("`", " ").split()
        for path in (
            "tools\\coordination\\stuck_queue_checks\\test_stuck_queue_checks.py",
            "tests\\coordination",
            "tests\\docs",
        ):
            self.assertIn(path, tokens)
        # CI-SHARD8-GUARDRAILS-COST-2 r2: test_coordination_guardrails.py left this step for the
        # heavy guardrails job; it must not be named here too, or two jobs would run it.
        self.assertNotIn("tools\\coordination\\test_coordination_guardrails.py", tokens)
        # STUCK-QUEUE-HANG-AND-CI-REVERT-1 r4: the stuck-queue suite stays collected in this step
        # (hosted CI); the r2 assertNotIn that pinned its removal is reversed.
        # No local-only exemption exists for it in test_ci_collects_every_test.py.

    def test_product_oracles_are_split_into_parts_behind_the_required_name(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        part = self._workflow_job(workflow, "windows-product-oracles-part")
        aggregator = self._workflow_job(workflow, "windows-product-oracles")

        self.assertIn("    name: Windows Product Oracles\n", aggregator)
        self.assertIn("    needs: windows-product-oracles-part\n", aggregator)
        self.assertIn("needs.windows-product-oracles-part.result", aggregator)
        self.assertIn('test "$PARTS_RESULT" = "success"', aggregator)
        self.assertIn("    if: ${{ always() }}\n", aggregator)
        self.assertNotIn("cancelled()", re.sub(r"(?m)^\s*#.*$", "", aggregator))

        # Part count is bound three ways: the matrix, the part name, and `$partCount`.
        matrix = re.search(r"(?m)^        part: \[([0-9, ]+)\]$", part)
        self.assertIsNotNone(matrix)
        # PRODUCT-ORACLES-PART-TIMEOUT-HEADROOM-1 adversary A1: an `exclude:` (or `include:`, or a
        # second axis) beside `part:` would dispatch fewer jobs than `$partCount` plans for, and the
        # shards of the missing part would never run. The strategy block holds exactly these lines.
        self.assertEqual(_strategy_block(part), ["strategy:", "fail-fast: false", "matrix:", matrix.group(0).strip()])
        part_numbers = [int(number) for number in matrix.group(1).split(",")]
        self.assertEqual(part_numbers, list(range(1, len(part_numbers) + 1)))
        # The check name is the line right under the job id (adversary pass 3 A2: a copy anywhere else,
        # such as an unused env block scalar, does not name the job).
        self.assertEqual(
            part.lstrip("\n").split("\n")[1], f"    name: Windows Product Oracles part ${{{{ matrix.part }}}}/{len(part_numbers)}"
        )
        self.assertEqual(re.findall(r"(?m)^\s*\$partCount = (\d+)$", part), [str(len(part_numbers))])
        self.assertIn("\n          $partText = '${{ matrix.part }}'\n", part)
        self.assertIn("\n          $part = [int]$partText\n", part)
        # The seeds are measured data (CI-FLAKE-PRODUCT-ORACLES-PART1-CHECK-GOLDEN-CAP-1), one per
        # part; test_ci_pipeline_part_budget.py prices every part against a stated budget.
        self.assertEqual(len(re.findall(r"(?m)^\s*\$partLoad = @\(", part)), 1)
        self.assertIn("$partLoad = @($weightTable.partSeedMillis | ForEach-Object { [long]$_ })", part)
        weights = json.loads((ROOT / "tools" / "testing" / "pipeline_test_weights.json").read_text(encoding="utf-8"))
        self.assertEqual(len(weights["partSeedMillis"]), len(part_numbers))
        self.assertTrue(all(isinstance(seed, int) for seed in weights["partSeedMillis"]))
        self.assertIsInstance(weights["defaultTestMillis"], int)
        # Coverage: the plan is split by an assignment over the full plan, proven a disjoint
        # cover in every part, and each part runs only its own shards.
        self.assertIn("pipeline parts do not cover each shard exactly once", part)
        self.assertIn("foreach ($shard in $myShards) {", part)
        self.assertNotIn("foreach ($shard in $shards)", part)
        # Once-per-run work stays on exactly one part each. The `if:` line is compared whole
        # (adversary A3: `(matrix.part == 2 || matrix.part == 5)` ran display parity twice and
        # made part 5 carry work its seed does not price), and no other step names a part.
        self.assertEqual(_once_per_run_owners(part), ONCE_PER_RUN_OWNERS)
        self.assertEqual(_stray_matrix_part_lines(part, len(part_numbers)), [])
        self.assertIn("if ($part -eq 2) {", part)
        golden_start = part.index("if ($part -eq 2) {")
        for owned in ("GOLDEN PRODUCERS", "STRESS-COMPLETE", "$stressFilter = 'ProcessingFilters.AggressiveX*'"):
            self.assertGreater(part.index(owned), golden_start, owned)
        # Every part adjudicates its own output against the expected-failure manifest.
        self.assertIn("& tools\\testing\\check-expected-failures.ps1 -SuiteOutput $suiteOutput", part)
        self.assertGreater(
            part.index("check-expected-failures.ps1 -SuiteOutput"),
            part.index("STRESS-COMPLETE achieved"),
        )
        # upload-artifact refuses a duplicate artifact name within a run.
        # _stray_matrix_part_lines above also pins it as a direct key of the upload step's `with:`.
        self.assertIn("\n          name: windows-product-oracles-pipeline-crash-forensics-part-${{ matrix.part }}\n", part)

    def test_protected_check_router_is_conservative_and_provider_specific(self) -> None:
        provider = classify_paths(
            [
                "tools/provider_control/mlv_lane_supervisor.py",
                ".github/workflows/provider-control-candidate.yml",
                ".github/requirements/provider-control.txt",
            ]
        )
        self.assertFalse(provider.product)
        self.assertFalse(provider.gui)
        self.assertEqual(provider.reason, "EXPLICIT_NA_PROVIDER_CONTROL_ONLY")

        for changed in (
            ["src/mlv/video_mlv.c"],
            ["platform/qt/MainWindow.cpp"],
            ["docs/unknown-surface.md"],
            [".github/workflows/tests.yml"],
        ):
            with self.subTest(changed=changed):
                route = classify_paths(changed)
                self.assertTrue(route.product)
                self.assertTrue(route.gui)

        with self.assertRaises(RouteError):
            classify_paths([])
        with self.assertRaises(RouteError):
            classify_paths(["tools/provider_control/../src/escape.c"])

    def test_pipeline_golden_sync_is_bound_to_frozen_known_good_output(self) -> None:
        golden = json.loads(
            (ROOT / "tests" / "fixtures" / "golden" / "pipeline_hashes.json").read_text(
                encoding="utf-8"
            )
        )
        phase3 = json.loads(
            (ROOT / "tests" / "fixtures" / "phase3_baselines" / "golden.json").read_text(
                encoding="utf-8"
            )
        )
        receipt = json.loads(
            (
                ROOT
                / "receipts"
                / "pipeline-golden-sync-deterministic-dither-20260819.json"
            ).read_text(encoding="utf-8")
        )

        canonical = json.dumps(
            golden,
            sort_keys=True,
            separators=(",", ":"),
            ensure_ascii=False,
        ).encode("utf-8")
        canonical_sha256 = hashlib.sha256(canonical).hexdigest()
        self.assertEqual(len(golden), 15)
        self.assertEqual(receipt["schema"], "mlv-app/pipeline-golden-sync-receipt/v1")
        self.assertEqual(receipt["disposition"], "STALE_ORACLE_SYNC")
        self.assertEqual(receipt["producerContract"]["keyCount"], len(golden))
        self.assertEqual(receipt["producerContract"]["testCount"], 7)
        self.assertEqual(receipt["producerContract"]["assertionCount"], 75)
        self.assertEqual(
            receipt["hostedCandidateArtifact"]["head"],
            "f5f8964c2d54df263fd325e80915c8cf799d18c6",
        )
        self.assertEqual(
            receipt["hostedCandidateArtifact"]["tree"],
            "5909be4d4c063a7da0c6b1147ac5b825e65db78b",
        )
        self.assertEqual(
            receipt["knownGoodArtifact"]["canonicalActualSha256"],
            canonical_sha256,
        )
        self.assertEqual(
            receipt["hostedCandidateArtifact"]["canonicalActualSha256"],
            canonical_sha256,
        )
        self.assertEqual(
            receipt["equivalence"]["updatedGoldenCanonicalSha256"],
            canonical_sha256,
        )
        self.assertEqual(
            receipt["knownGoodArtifact"]["actualJsonSha256"],
            receipt["hostedCandidateArtifact"]["actualJsonSha256"],
        )
        self.assertTrue(receipt["equivalence"]["knownGoodAndHostedActualByteIdentical"])
        self.assertEqual(receipt["equivalence"]["semanticDeltaCount"], 0)

        phase3_frames = {
            frame["frame"]: frame["sha256"]
            for frame in phase3["clips"][0]["frames"]
        }
        self.assertEqual(golden["tiny_dual_iso.full16.frame0"], phase3_frames[0])
        self.assertEqual(golden["tiny_dual_iso.full16.frame1"], phase3_frames[1])
        self.assertFalse(receipt["scope"]["productSourceChanged"])
        self.assertFalse(receipt["scope"]["runtimeBehaviorChanged"])
        self.assertFalse(receipt["scope"]["providerAuthority"])
        self.assertFalse(receipt["scope"]["reblessAuthority"])
        self.assertEqual(receipt["scope"]["automaticLaunchGate"], "CLOSED")
        self.assertTrue(receipt["scope"]["humanBeforeAfterReviewRequired"])

    def test_autonomous_golden_authority_is_fail_closed_and_recuses_proposer(self) -> None:
        policy_path = (
            ROOT / "tools" / "repo_hygiene" / "autonomous-golden-authority.json"
        )
        schema_path = (
            ROOT
            / "tools"
            / "repo_hygiene"
            / "autonomous-golden-authority.schema.json"
        )
        policy = json.loads(policy_path.read_text(encoding="utf-8"))
        schema = json.loads(schema_path.read_text(encoding="utf-8"))
        validator = Draft202012Validator(schema)
        validator.validate(policy)

        self.assertTrue(
            policy["ownerDelegation"]["routineHumanApprovalRequiredUntilActivation"]
        )
        self.assertFalse(
            policy["ownerDelegation"]["postActivationRoutineHumanApprovalRequired"]
        )
        self.assertEqual(
            policy["ownerDelegation"]["defaultOnAmbiguity"],
            "REJECT_PRESERVE_BASELINE",
        )
        self.assertTrue(policy["authorityBoundary"]["implementationProposerRecused"])
        self.assertFalse(policy["authorityBoundary"]["providerRuntimeAuthority"])
        self.assertEqual(policy["authorityBoundary"]["automaticLaunchGate"], "CLOSED")
        self.assertEqual(
            policy["authorityBoundary"]["goldenPromotionAuthority"],
            "NOT_INSTALLED",
        )
        self.assertTrue(
            policy["independence"]["modelConsensusCannotOverrideOutputFailure"]
        )
        self.assertGreaterEqual(
            policy["decisionClasses"]["B_MECHANICALLY_PREDICTED"][
                "independentHostedRuns"
            ],
            2,
        )
        required_core_signers = [
            "HOSTED_PRODUCT_ORACLE",
            "STRANGER_REVIEW",
            "HUB_DOCTRINE",
        ]
        for decision_class in (
            "A_REPRESENTATION_ONLY",
            "B_MECHANICALLY_PREDICTED",
        ):
            self.assertEqual(
                policy["decisionClasses"][decision_class]["requiredSignerClasses"],
                required_core_signers,
            )
            self.assertGreaterEqual(
                policy["decisionClasses"][decision_class]["shadowCycles"], 1
            )
        class_c = policy["decisionClasses"]["C_AESTHETIC_DEFAULT_OR_AMBIGUOUS"]
        self.assertEqual(class_c["minimumSignerClasses"], 5)
        self.assertTrue(class_c["unanimous"])
        self.assertTrue(class_c["requiresStandingBoundedPolicy"])
        self.assertEqual(class_c["whenPolicyMissing"], "REJECT_PRESERVE_BASELINE")
        self.assertEqual(class_c["requiredSignerClasses"], policy["signerClasses"])
        self.assertEqual(
            policy["ownerDelegation"]["humanOverrideActions"],
            ["REJECT", "SAFETY_CLOSE", "ROLLBACK"],
        )
        self.assertFalse(policy["ownerDelegation"]["humanOverrideMayPromote"])
        self.assertFalse(policy["ownerDelegation"]["objectiveVetoMayBeOverridden"])
        self.assertTrue(
            policy["promotion"]["promotionCommitMayChangeOnlyGoldenAndReceipt"]
        )

        hostile_mutations = (
            (
                "routine human gate restored",
                ("ownerDelegation", "routineHumanApprovalRequiredUntilActivation"),
                False,
            ),
            (
                "ambiguity auto-approved",
                ("ownerDelegation", "defaultOnAmbiguity"),
                "AUTO_APPROVE",
            ),
            (
                "proposer self-approval",
                ("authorityBoundary", "implementationProposerRecused"),
                False,
            ),
            (
                "provider authority smuggled",
                ("authorityBoundary", "providerRuntimeAuthority"),
                True,
            ),
            (
                "model vote overrides output",
                ("independence", "modelConsensusCannotOverrideOutputFailure"),
                False,
            ),
            (
                "class C skips standing policy",
                (
                    "decisionClasses",
                    "C_AESTHETIC_DEFAULT_OR_AMBIGUOUS",
                    "requiresStandingBoundedPolicy",
                ),
                False,
            ),
            (
                "promotion mixes product",
                ("promotion", "promotionCommitMayChangeOnlyGoldenAndReceipt"),
                False,
            ),
            (
                "human override promotes",
                ("ownerDelegation", "humanOverrideMayPromote"),
                True,
            ),
            (
                "objective veto overridden",
                ("ownerDelegation", "objectiveVetoMayBeOverridden"),
                True,
            ),
        )
        for label, path, value in hostile_mutations:
            with self.subTest(label=label):
                hostile = json.loads(json.dumps(policy))
                target = hostile
                for key in path[:-1]:
                    target = target[key]
                target[path[-1]] = value
                self.assertTrue(list(validator.iter_errors(hostile)))

        for field in ("requiredEvidence", "failClosedOn", "activationPrerequisites"):
            for index, token in enumerate(policy[field]):
                with self.subTest(field=field, deleted=token):
                    hostile = json.loads(json.dumps(policy))
                    del hostile[field][index]
                    self.assertTrue(list(validator.iter_errors(hostile)))
                with self.subTest(field=field, substituted=token):
                    hostile = json.loads(json.dumps(policy))
                    hostile[field][index] = "ARBITRARY_WEAK_LABEL"
                    self.assertTrue(list(validator.iter_errors(hostile)))

        for decision_class in (
            "A_REPRESENTATION_ONLY",
            "B_MECHANICALLY_PREDICTED",
            "C_AESTHETIC_DEFAULT_OR_AMBIGUOUS",
        ):
            with self.subTest(decision_class=decision_class, weakened_signers=True):
                hostile = json.loads(json.dumps(policy))
                hostile["decisionClasses"][decision_class]["requiredSignerClasses"] = [
                    "STRANGER_REVIEW"
                ]
                self.assertTrue(list(validator.iter_errors(hostile)))

        for receipt_schema_name in (
            "autonomous-golden-signer-receipt.schema.json",
            "autonomous-golden-promotion-receipt.schema.json",
        ):
            receipt_schema = json.loads(
                (ROOT / "tools" / "repo_hygiene" / receipt_schema_name).read_text(
                    encoding="utf-8"
                )
            )
            Draft202012Validator.check_schema(receipt_schema)

        docs = (ROOT / "docs" / "autonomous-golden-authority.md").read_text(
            encoding="utf-8"
        )
        agents = (ROOT / "AGENTS.md").read_text(encoding="utf-8")
        self.assertIn("receipts, not approval requests", docs)
        self.assertRegex(docs, r"cannot\s+vote a failing output gate green")
        self.assertIn("human golden approval remains mandatory", docs)
        self.assertIn("Human approval remains mandatory today", agents)
        self.assertIn("docs/autonomous-golden-authority.md", agents)

    def test_autonomous_golden_receipts_reject_illegal_edges_replay_and_false_independence(
        self,
    ) -> None:
        schema_root = ROOT / "tools" / "repo_hygiene"
        signer_schema = json.loads(
            (schema_root / "autonomous-golden-signer-receipt.schema.json").read_text(
                encoding="utf-8"
            )
        )
        promotion_schema = json.loads(
            (
                schema_root / "autonomous-golden-promotion-receipt.schema.json"
            ).read_text(encoding="utf-8")
        )
        signer_validator = Draft202012Validator(signer_schema)
        promotion_validator = Draft202012Validator(promotion_schema)
        reveal_nonce = "a" * 64
        signer_receipt = {
            "schema": "mlv-app/autonomous-golden-signer-receipt/v1",
            "receiptId": "agr-" + "1" * 32,
            "proposalDigest": "sha256:" + "2" * 64,
            "policyDigest": "sha256:" + "3" * 64,
            "evidenceDigest": "sha256:" + "4" * 64,
            "decisionClass": "A_REPRESENTATION_ONLY",
            "signerClass": "HOSTED_PRODUCT_ORACLE",
            "signerId": "hosted-oracle-1",
            "keyId": "oracle-key-1",
            "keySha256": "sha256:" + "5" * 64,
            "registryEpoch": 7,
            "modelFamily": "objective-hosted-runner",
            "operatorClass": "HOSTED_ORACLE",
            "proposerId": "implementation-lane",
            "brokerId": "golden-broker-1",
            "commitNonceSha256": "sha256:"
            + hashlib.sha256(reveal_nonce.encode("utf-8")).hexdigest(),
            "revealNonce": reveal_nonce,
            "committedVerdictSha256": "",
            "verdict": "APPROVE",
            "issuedAtUtc": "2026-08-19T20:00:00Z",
            "expiresAtUtc": "2026-08-19T21:00:00Z",
            "signatureHmacSha256": "sha256:" + "6" * 64,
            "authority": False,
        }
        signer_receipt["committedVerdictSha256"] = signer_commitment(signer_receipt)
        signer_validator.validate(signer_receipt)
        validate_signer_receipt_semantics(signer_receipt)

        semantic_signer_hostiles = (
            ("signer aliases proposer", {"signerId": "implementation-lane"}),
            ("signer aliases broker", {"signerId": "golden-broker-1"}),
            ("expiry precedes issue", {"expiresAtUtc": "2026-08-19T19:59:59Z"}),
            ("receipt lifetime unbounded", {"expiresAtUtc": "2026-08-20T20:00:00Z"}),
            ("reveal does not match commitment", {"revealNonce": "b" * 64}),
        )
        for label, changes in semantic_signer_hostiles:
            with self.subTest(label=label):
                hostile = dict(signer_receipt)
                hostile.update(changes)
                with self.assertRaises(ValueError):
                    validate_signer_receipt_semantics(hostile)
        with self.assertRaisesRegex(ValueError, "replayed"):
            validate_signer_receipt_semantics(
                signer_receipt, consumed_receipt_ids={signer_receipt["receiptId"]}
            )

        promotion_receipt = {
            "schema": "mlv-app/autonomous-golden-promotion-receipt/v1",
            "transactionId": "agt-" + "7" * 32,
            "decisionClass": "A_REPRESENTATION_ONLY",
            "state": "PREPARED",
            "previousState": None,
            "proposalDigest": "sha256:" + "2" * 64,
            "policyDigest": "sha256:" + "3" * 64,
            "evidenceDigest": "sha256:" + "4" * 64,
            "signerReceiptDigests": [
                "sha256:" + "7" * 64,
                "sha256:" + "8" * 64,
                "sha256:" + "9" * 64,
            ],
            "expectedHead": "a" * 40,
            "resultHead": None,
            "oldGoldenSha256": "sha256:" + "a" * 64,
            "proposedGoldenSha256": "sha256:" + "b" * 64,
            "shadowReceiptSha256": None,
            "rollbackReceiptSha256": None,
            "quarantineReason": None,
            "sequence": 1,
            "issuedAtUtc": "2026-08-19T20:00:00Z",
            "brokerId": "golden-broker-1",
            "brokerSignatureHmacSha256": "sha256:" + "c" * 64,
            "providerAuthority": False,
            "automaticLaunchGate": "CLOSED",
        }
        promotion_validator.validate(promotion_receipt)
        validate_promotion_receipt_semantics(promotion_receipt)

        schema_promotion_hostiles = (
            ("prepared from committed", {"previousState": "COMMITTED"}),
            (
                "committed skips shadow",
                {
                    "state": "COMMITTED",
                    "previousState": "PREPARED",
                    "resultHead": "b" * 40,
                    "shadowReceiptSha256": "sha256:" + "d" * 64,
                },
            ),
            (
                "rollback lacks receipt",
                {
                    "state": "ROLLED_BACK",
                    "previousState": "COMMITTED",
                    "resultHead": "b" * 40,
                    "shadowReceiptSha256": "sha256:" + "d" * 64,
                },
            ),
            (
                "quarantine lacks reason",
                {"state": "QUARANTINED", "previousState": "PREPARED"},
            ),
            (
                "class C has only three signers",
                {"decisionClass": "C_AESTHETIC_DEFAULT_OR_AMBIGUOUS"},
            ),
        )
        for label, changes in schema_promotion_hostiles:
            with self.subTest(label=label):
                hostile = dict(promotion_receipt)
                hostile.update(changes)
                self.assertTrue(list(promotion_validator.iter_errors(hostile)))

    def test_protected_check_receipt_binds_exact_git_diff_and_refuses_divergence(self) -> None:
        repo = self.init_repo()
        base = git(repo, "rev-parse", "HEAD").stdout.strip()
        provider = repo / "tools" / "provider_control" / "candidate.py"
        provider.parent.mkdir(parents=True)
        provider.write_text("CLOSED = True\n", encoding="utf-8")
        git(repo, "add", "tools/provider_control/candidate.py")
        git(repo, "commit", "-m", "provider-only")
        head = git(repo, "rev-parse", "HEAD").stdout.strip()

        receipt = build_receipt(repo, base, head)
        self.assertEqual(receipt["schema"], "mlv-protected-check-route/v1")
        self.assertFalse(receipt["authority"])
        self.assertEqual(receipt["git"]["base"], base)
        self.assertEqual(receipt["git"]["baseTip"], base)
        self.assertEqual(receipt["git"]["head"], head)
        self.assertRegex(receipt["git"]["tree"], r"^[0-9a-f]{40}$")
        self.assertRegex(receipt["git"]["diffSha256"], r"^[0-9a-f]{64}$")
        self.assertEqual(receipt["changedPaths"], ["tools/provider_control/candidate.py"])
        self.assertFalse(receipt["route"]["productOraclesRequired"])
        self.assertFalse(receipt["route"]["forcedReal"])
        self.assertEqual(
            receipt["route"]["productOracleCredit"],
            "EXPLICIT_NA_NON_PRODUCT_DIFF",
        )

        forced = build_receipt(repo, base, head, force_real=True)
        self.assertTrue(forced["route"]["forcedReal"])
        self.assertTrue(forced["route"]["productOraclesRequired"])
        self.assertTrue(forced["route"]["guiPilotRequired"])
        self.assertEqual(forced["route"]["reason"], "MANUAL_DISPATCH_RUN_REAL_ORACLES")
        self.assertEqual(forced["route"]["productOracleCredit"], "RUN_REQUIRED")

        side = git(repo, "rev-parse", "HEAD^").stdout.strip()
        with self.assertRaises(RouteError):
            build_receipt(repo, head, side)

        divergent = repo / "divergent.txt"
        git(repo, "checkout", "-b", "divergent", base)
        divergent.write_text("base moved\n", encoding="utf-8")
        git(repo, "add", "divergent.txt")
        git(repo, "commit", "-m", "divergent base tip")
        base_tip = git(repo, "rev-parse", "HEAD").stdout.strip()
        diverged_receipt = build_receipt(repo, base_tip, head)
        self.assertEqual(diverged_receipt["git"]["baseTip"], base_tip)
        self.assertEqual(diverged_receipt["git"]["base"], base)
        self.assertEqual(
            diverged_receipt["changedPaths"],
            ["tools/provider_control/candidate.py"],
        )

    def test_release_workflows_are_bounded_serialized_and_non_attesting_while_blocked(self) -> None:
        workflow_dir = ROOT / ".github" / "workflows"
        release_workflows = (
            workflow_dir / "Linux.yml",
            workflow_dir / "Windows.yml",
            workflow_dir / "macOS-Arm64.yml",
            workflow_dir / "macOS-Intel.yml",
        )
        for workflow_path in release_workflows:
            workflow = workflow_path.read_text(encoding="utf-8")
            trigger_section = workflow[: workflow.index("\npermissions:")]
            self.assertEqual(trigger_section.count("workflow_dispatch:"), 1)
            self.assertNotIn("branches:", trigger_section)
            self.assertIn(
                "concurrency:\n"
                "  group: release-${{ github.workflow }}-${{ github.ref }}\n"
                "  cancel-in-progress: false",
                workflow,
            )
            self.assertNotIn("if: github.ref == 'refs/heads/master'", workflow)
            self.assertIn("    timeout-minutes: 120", workflow)
            self.assertNotIn("attestations: write", workflow)
            self.assertNotIn("id-token: write", workflow)
            self.assertNotIn("actions/attest", workflow)
            self.assertNotIn("Attest build provenance", workflow)

    def test_all_tracked_workflow_actions_are_immutably_pinned_and_inventoried(self) -> None:
        workflow_dir = ROOT / ".github" / "workflows"
        discovered_workflows = sorted(
            [*workflow_dir.glob("*.yml"), *workflow_dir.glob("*.yaml")],
            key=lambda path: path.as_posix().lower(),
        )
        tracked_result = git(
            ROOT,
            "ls-files",
            "--",
            ".github/workflows/*.yml",
            ".github/workflows/*.yaml",
        )
        tracked_workflows = {
            (ROOT / line.strip()).resolve()
            for line in tracked_result.stdout.splitlines()
            if line.strip()
        }
        self.assertEqual(
            {path.resolve() for path in discovered_workflows},
            tracked_workflows,
            "the guard must scan every and only tracked top-level GitHub workflow",
        )

        expected_remote_inventory = Counter(
            {
                # WINDOWS-RELEASE-CUDA-DLL-PACKAGING-1: Windows.yml's cuda-backend job adds one
                # checkout and one upload; its build job downloads that artifact (download v8).
                ("actions/checkout", "v5"): 18,
                ("actions/setup-python", "v6"): 16,
                ("actions/upload-artifact", "v7"): 14,
                ("actions/download-artifact", "v8"): 1,
                ("ConorMacBride/install-package", "v1"): 3,
            }
        )
        observed_remote_inventory: Counter[tuple[str, str]] = Counter()
        revisions_by_action_major: dict[tuple[str, str], set[str]] = {}
        credential_isolated_checkout_sites = 0
        local_action_pattern = re.compile(
            r"^\./(?!\.\.(?:/|$))(?!.*(?:/)\.\.(?:/|$))[A-Za-z0-9_.\/-]+$"
        )
        remote_action_pattern = re.compile(
            r"^(?P<action>[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+(?:/[A-Za-z0-9_.-]+)*)"
            r"@(?P<revision>[0-9a-f]{40})$"
        )

        for workflow_path in discovered_workflows:
            workflow_text = workflow_path.read_text(encoding="utf-8")
            permissions_declarations = re.findall(
                r"(?m)^(?P<indent>[ \t]*)permissions:\s*",
                workflow_text,
            )
            self.assertEqual(
                permissions_declarations,
                [""],
                f"{workflow_path.relative_to(ROOT)} may not add job-level token permissions",
            )
            permissions_blocks = re.findall(
                r"(?m)^permissions:\s*\r?\n((?:[ \t]+[^\r\n]*(?:\r?\n|$))+)",
                workflow_text,
            )
            self.assertEqual(
                len(permissions_blocks),
                1,
                f"{workflow_path.relative_to(ROOT)} must declare one top-level permissions block",
            )
            observed_permissions = [
                line.strip() for line in permissions_blocks[0].splitlines() if line.strip()
            ]
            expected_permissions = ["contents: read"]
            self.assertEqual(
                observed_permissions,
                expected_permissions,
                f"{workflow_path.relative_to(ROOT)} must grant only its reviewed top-level permissions",
            )
            credential_isolated_checkout_sites += len(
                re.findall(
                    r"(?m)^\s*- uses: actions/checkout@[0-9a-f]{40} # v5\r?\n"
                    r"\s+with:\r?\n"
                    r"\s+persist-credentials: false\s*$",
                    workflow_text,
                )
            )
            for line_number, line in enumerate(workflow_text.splitlines(), start=1):
                match = re.match(r"^\s*(?:-\s+)?uses\s*:\s*(.*?)\s*$", line)
                if not match:
                    continue
                raw_target = match.group(1)
                target, comment_separator, version_comment = raw_target.partition(" #")
                target = target.strip().strip("\"'")
                location = f"{workflow_path.relative_to(ROOT)}:{line_number}"
                self.assertFalse(
                    target.startswith("docker://"),
                    f"{location}: Docker actions are forbidden absent a reviewed digest policy",
                )
                if target.startswith("./"):
                    self.assertRegex(
                        target,
                        local_action_pattern,
                        f"{location}: local actions must be explicit safe ./ paths",
                    )
                    continue

                remote_match = remote_action_pattern.fullmatch(target)
                self.assertIsNotNone(
                    remote_match,
                    f"{location}: remote actions must use owner/repo[/path]@<full-40-hex-SHA>",
                )
                assert remote_match is not None
                version = version_comment.strip() if comment_separator else ""
                version_match = re.fullmatch(r"(?P<major>v[0-9]+)(?:\.[0-9]+){0,2}", version)
                self.assertIsNotNone(
                    version_match,
                    f"{location}: immutable pins require an explicit major/version comment",
                )
                assert version_match is not None
                action_major = (remote_match.group("action"), version_match.group("major"))
                observed_remote_inventory[action_major] += 1
                revisions_by_action_major.setdefault(action_major, set()).add(
                    remote_match.group("revision")
                )

        self.assertEqual(
            observed_remote_inventory,
            expected_remote_inventory,
            "remote action additions or major changes require an explicit reviewed inventory update",
        )
        inconsistent_revisions = {
            f"{action}@{major}": sorted(revisions)
            for (action, major), revisions in revisions_by_action_major.items()
            if len(revisions) != 1
        }
        self.assertFalse(
            inconsistent_revisions,
            "each action+major must use one consistent immutable SHA across all workflows: "
            f"{inconsistent_revisions}",
        )
        self.assertEqual(
            credential_isolated_checkout_sites,
            expected_remote_inventory[("actions/checkout", "v5")],
            "every checkout v5 site must set persist-credentials: false",
        )
        upload_artifact_majors = {
            int(major.removeprefix("v"))
            for action, major in observed_remote_inventory
            if action == "actions/upload-artifact"
        }
        self.assertEqual(
            upload_artifact_majors,
            {7},
            "all artifact uploads must use the official Node 24-capable v7 action line",
        )

    def test_linuxdeploy_downloads_are_fixed_and_checksum_verified(self) -> None:
        workflow_dir = ROOT / ".github" / "workflows"
        all_workflows = "\n".join(
            path.read_text(encoding="utf-8")
            for path in sorted([*workflow_dir.glob("*.yml"), *workflow_dir.glob("*.yaml")])
        )
        self.assertNotIn(
            "miurahr/install-linuxdeploy-action",
            all_workflows,
            "the retired Node 16 LinuxDeploy installer action must not return",
        )

        linux_workflow = (workflow_dir / "Linux.yml").read_text(encoding="utf-8")
        step_headings = list(re.finditer(r"(?m)^    - name:\s*([^\r\n]+)\r?$", linux_workflow))

        def named_step(name: str) -> tuple[int, str]:
            matches = [
                (index, heading)
                for index, heading in enumerate(step_headings)
                if heading.group(1).strip() == name
            ]
            self.assertEqual(len(matches), 1, f"Linux.yml must contain exactly one {name!r} step")
            index, heading = matches[0]
            end = step_headings[index + 1].start() if index + 1 < len(step_headings) else len(linux_workflow)
            return heading.start(), linux_workflow[heading.start() : end]

        install_step_offset, install_step = named_step("Install pinned LinuxDeploy tools")
        create_step_offset, create_step = named_step("Create Appimage")
        self.assertLess(
            install_step_offset,
            create_step_offset,
            "the verified LinuxDeploy install/PATH step must run before Create Appimage",
        )
        self.assertIn('printf \'%s\\n\' "${tools_dir}" >> "${GITHUB_PATH}"', install_step)

        def bare_linuxdeploy_invocations(step: str) -> list[str]:
            return re.findall(
                r"(?m)^\s*(linuxdeploy-x86_64\.AppImage)(?=\s|$)",
                step,
            )

        self.assertEqual(
            bare_linuxdeploy_invocations(create_step),
            ["linuxdeploy-x86_64.AppImage"],
            "Create Appimage must invoke the PATH-resolved LinuxDeploy binary exactly once",
        )
        self.assertEqual(
            create_step.count("linuxdeploy-x86_64.AppImage"),
            1,
            "Create Appimage may not contain a second prefixed or absolute LinuxDeploy invocation",
        )
        for prefix in ("./", "/tmp/linuxdeploy-tools/"):
            falsified_step = create_step.replace(
                "linuxdeploy-x86_64.AppImage",
                f"{prefix}linuxdeploy-x86_64.AppImage",
                1,
            )
            self.assertEqual(
                bare_linuxdeploy_invocations(falsified_step),
                [],
                f"the bare-command guard must reject the {prefix!r} prefix",
            )

        self.assertNotRegex(
            linux_workflow,
            r"(?i)(?:releases/download/)?continuous",
            "LinuxDeploy downloads must never use the mutable continuous channel",
        )
        expected_assets = {
            "linuxdeploy-x86_64.AppImage": (
                "https://github.com/linuxdeploy/linuxdeploy/releases/download/"
                "1-alpha-20251107-1/linuxdeploy-x86_64.AppImage",
                "c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d",
            ),
            "linuxdeploy-plugin-qt-x86_64.AppImage": (
                "https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/"
                "1-alpha-20250213-1/linuxdeploy-plugin-qt-x86_64.AppImage",
                "15106be885c1c48a021198e7e1e9a48ce9d02a86dd0a1848f00bdbf3c1c92724",
            ),
            "linuxdeploy-plugin-appimage-x86_64.AppImage": (
                "https://github.com/linuxdeploy/linuxdeploy-plugin-appimage/releases/download/"
                "1-alpha-20250213-1/linuxdeploy-plugin-appimage-x86_64.AppImage",
                "992d502a248e14ab185448ddf6f6e7d25558cb84d4623c354c3af350c25fccb3",
            ),
        }
        observed_urls = re.findall(
            r"https://github\.com/linuxdeploy/[A-Za-z0-9_.-]+/releases/download/"
            r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+",
            linux_workflow,
        )
        self.assertEqual(observed_urls, [asset[0] for asset in expected_assets.values()])
        observed_checksums = {
            filename: checksum
            for checksum, filename in re.findall(
                r"(?m)^\s+([0-9a-f]{64})  "
                r"(linuxdeploy(?:-plugin-(?:qt|appimage))?-x86_64\.AppImage)\s*$",
                linux_workflow,
            )
        }
        self.assertEqual(
            observed_checksums,
            {filename: checksum for filename, (_, checksum) in expected_assets.items()},
        )
        self.assertEqual(linux_workflow.count("curl --fail --location --retry 5 --retry-all-errors"), 3)
        self.assertIn("sha256sum -c SHA256SUMS", linux_workflow)
        self.assertIn('printf \'%s\\n\' "${tools_dir}" >> "${GITHUB_PATH}"', linux_workflow)
        self.assertLess(install_step.index("sha256sum -c"), install_step.index("chmod +x"))
        self.assertLess(install_step.index("chmod +x"), install_step.index('"${GITHUB_PATH}"'))

    def test_linux_qt_dependency_preflight_executes_and_fails_closed(self) -> None:
        workflow = (ROOT / ".github/workflows/Linux.yml").read_text(encoding="utf-8")
        match = re.search(
            r"(?ms)^    - name: Verify Qt Linux runtime dependencies\n      run: \|\n(.*?)(?=^    - name:)",
            workflow,
        )
        self.assertIsNotNone(match)
        body = textwrap.dedent(match.group(1))
        self.assertLess(workflow.index("- name: Install Qt 6.10.2"), match.start())
        self.assertLess(match.start(), workflow.index("- name: Build\n"))
        bash = shutil.which("bash")
        if os.name == "nt":
            git_exe = shutil.which("git")
            git_bash = Path(git_exe).resolve().parents[1] / "bin/bash.exe" if git_exe else None
            if git_bash and git_bash.is_file():
                bash = str(git_bash)
            else:
                self.skipTest("Git Bash is required for the Windows shell fixture")
        if not bash:
            self.fail("bash is required for the Linux workflow fixture")
        with tempfile.TemporaryDirectory(prefix="mlv-qt-deps-") as td:
            root = Path(td)
            qt = root / "qt"
            for name in ("lib/libQt6Multimedia.so", "plugins/multimedia/libffmpegmediaplugin.so"):
                library = qt / name
                library.parent.mkdir(parents=True, exist_ok=True)
                library.write_bytes(b"inert fixture")
            fake_bin = root / "bin"
            fake_bin.mkdir()
            fake_ldd = fake_bin / "ldd"
            fake_ldd.write_text(
                "#!/bin/sh\n"
                "case \"$MLV_TEST_LDD_MODE\" in\n"
                "  good) printf 'libpulse.so.0 => /usr/lib/libpulse.so.0\\n' ;;\n"
                "  missing) printf 'libpulse.so.0 => not found\\n' ;;\n"
                "  error) exit 2 ;;\n"
                "esac\n", encoding="utf-8",
            )
            fake_ldd.chmod(0o755)
            prelude = 'export PATH="${MLV_TEST_BIN}:${PATH}"\n'
            if os.name == "nt":
                prelude = 'export PATH="$(cygpath -u "$MLV_TEST_BIN"):${PATH}"\n'
            script = root / "preflight.sh"
            script.write_text(prelude + body, encoding="utf-8")
            env = dict(os.environ, QT_ROOT_DIR=qt.as_posix(), RUNNER_TEMP=root.as_posix(),
                       MLV_TEST_BIN=fake_bin.as_posix())
            for mode, expected in (("good", 0), ("missing", 1), ("error", 2)):
                with self.subTest(mode=mode):
                    env["MLV_TEST_LDD_MODE"] = mode
                    # The fixture is not what is under test, so a healthy slow host must not
                    # fail it: wait for the script's own exit and keep this only as a hang
                    # ceiling. Measured over 44 hosted shard logs (runs 38153636205..38192197085,
                    # 2026-10-11/12): windows n=22 median 0.9 s, max 3.2 s; ubuntu n=22 median
                    # 0.02 s, max 0.02 s. The former fixed 15 s cut a cold first Git Bash start
                    # on a windows runner (job 114345530850, windows shard 3/8, run 38097218260).
                    # 300 s is about 90x the worst healthy duration.
                    try:
                        result = subprocess.run([bash, script.as_posix()], env=env, text=True,
                                                capture_output=True, timeout=300)
                    except subprocess.TimeoutExpired as exc:
                        self.fail(f"Qt preflight fixture (mode={mode}) did not exit within "
                                  f"{exc.timeout:g} s; bash is hung, not slow")
                    self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
                    if mode == "missing":
                        self.assertIn("libpulse.so.0 => not found", result.stdout)
                        self.assertIn("Qt Linux runtime dependencies are missing", result.stderr)

    def test_windows_and_linux_release_toolchains_are_fail_closed(self) -> None:
        workflow_dir = ROOT / ".github" / "workflows"
        permissive_shell = re.compile(
            r"(?im)(?:\|\|\s*(?:true|:)(?:\s|$)|(?:;|&&)\s*true(?:\s|$)|"
            r"^\s*set\s+\+(?:e|o\s+errexit)\b)"
        )

        def named_step_blocks(text: str) -> list[tuple[str, str]]:
            matches = list(re.finditer(r"(?m)^    - name:\s*([^\r\n]+)\s*$", text))
            return [
                (
                    match.group(1).strip(),
                    text[
                        match.start() : matches[index + 1].start()
                        if index + 1 < len(matches)
                        else len(text)
                    ],
                )
                for index, match in enumerate(matches)
            ]

        def assert_unique_order(text: str, expected_order: tuple[str, ...]) -> dict[str, str]:
            steps = named_step_blocks(text)
            names = [name for name, _ in steps]
            for name in expected_order:
                self.assertEqual(names.count(name), 1, f"expected one step named {name!r}")
            positions = [names.index(name) for name in expected_order]
            self.assertEqual(positions, sorted(positions))
            return dict(steps)

        def replace_in_named_step(text: str, name: str, old: str, new: str) -> str:
            pattern = re.compile(
                rf"(?ms)^    - name:\s*{re.escape(name)}\s*$.*?(?=^    - name:|\Z)"
            )
            matches = list(pattern.finditer(text))
            self.assertEqual(len(matches), 1, f"expected one step named {name!r}")
            match = matches[0]
            block = match.group(0)
            self.assertEqual(block.count(old), 1, f"expected one {old!r} in {name!r}")
            replacement = block.replace(old, new, 1)
            return text[: match.start()] + replacement + text[match.end() :]

        def assert_common_fail_closed(text: str) -> None:
            self.assertNotRegex(text, r"(?im)^\s*continue-on-error\s*:")
            self.assertNotRegex(text, permissive_shell)

        def assert_windows_policy(text: str) -> None:
            assert_common_fail_closed(text)
            blocks = assert_unique_order(
                text,
                (
                    "Install hash-locked Python dependencies",
                    "Install OpenSSL",
                    "Install Qt 6.10.2 + MinGW 13.1",
                    "Verify Windows build toolchain",
                    "Build",
                    "Print toolchain",
                    "Upload toolchain receipt",
                    "Generate single-build release evidence",
                    "Save build artifact",
                ),
            )
            self.assertIn("timeout-minutes: 15", blocks["Install OpenSSL"])
            self.assertIn("timeout-minutes: 15", blocks["Install hash-locked Python dependencies"])
            self.assertIn("timeout-minutes: 20", blocks["Install Qt 6.10.2 + MinGW 13.1"])
            self.assertIn(
                "choco install openssl --yes --no-progress --limit-output --execution-timeout=600",
                blocks["Install OpenSSL"],
            )
            self.assertIn("if ($LASTEXITCODE -ne 0) { throw", blocks["Install OpenSSL"])
            self.assertIn("--require-hashes -r .github/requirements/aqtinstall.txt", blocks["Install hash-locked Python dependencies"])

            install_block = blocks["Install Qt 6.10.2 + MinGW 13.1"]
            for required_token in (
                'python -m aqt install-qt --outputdir "$env:QT_OUTPUT_DIR" windows desktop "$env:QT_VERSION" win64_mingw -m qtmultimedia',
                "for ($attempt = 1; $attempt -le 3; $attempt++)",
                'if (-not $qtReady) { throw "aqt Qt install failed or qmake.exe is missing after 3 attempts (exit=$qtExit)" }',
                'python -m aqt install-tool --outputdir "$env:QT_OUTPUT_DIR" windows desktop tools_mingw1310 qt.tools.win64_mingw1310',
                'if (-not $mingwReady) { throw "aqt MinGW install failed or required tools are missing after 3 attempts (exit=$mingwExit)" }',
                '"QMAKE_EXE=$qtQmake" >> $env:GITHUB_ENV',
                '"WINDEPLOYQT_EXE=$(Join-Path $qtRoot \'bin\\windeployqt.exe\')" >> $env:GITHUB_ENV',
                '"MAKE_EXE=$mingwMake" >> $env:GITHUB_ENV',
                '"GXX_EXE=$mingwGxx" >> $env:GITHUB_ENV',
                '"MINGW_BIN=$(Join-Path $mingwRoot \'bin\')" >> $env:GITHUB_ENV',
            ):
                self.assertIn(required_token, install_block)

            verify_block = blocks["Verify Windows build toolchain"]
            required_executables_match = re.search(
                r"(?ms)^\s*\$requiredExecutables\s*=\s*@\((.*?)^\s*\)",
                verify_block,
            )
            self.assertIsNotNone(required_executables_match)
            required_executables = required_executables_match.group(1)
            for executable_token in (
                '(Join-Path $env:OPENSSL_BIN "openssl.exe")',
                "$env:QMAKE_EXE",
                "$env:WINDEPLOYQT_EXE",
                "$env:MAKE_EXE",
                "$env:GXX_EXE",
            ):
                self.assertEqual(required_executables.count(executable_token), 1)
            for required_token in (
                "Test-Path -LiteralPath $executable -PathType Leaf",
                'Get-ChildItem -LiteralPath $env:OPENSSL_BIN -Filter "libcrypto*.dll" -File',
                'Get-ChildItem -LiteralPath $env:OPENSSL_BIN -Filter "libssl*.dll" -File',
                "if ($cryptoDlls.Count -eq 0) { throw",
                "if ($sslDlls.Count -eq 0) { throw",
                '"OPENSSL_CRYPTO_DLLS=$($cryptoDlls.FullName -join \';\')" >> $env:GITHUB_ENV',
                '"OPENSSL_SSL_DLLS=$($sslDlls.FullName -join \';\')" >> $env:GITHUB_ENV',
                "$qmakeBin = [IO.Path]::GetFullPath((Split-Path -Parent $env:QMAKE_EXE))",
                "$deployBin = [IO.Path]::GetFullPath((Split-Path -Parent $env:WINDEPLOYQT_EXE))",
                "if ($deployBin -ne $qmakeBin)",
                "& $env:GXX_EXE --version",
                'if ($LASTEXITCODE -ne 0) { throw "exact MinGW g++ executable probe failed" }',
                "$compilerVersion = (& $env:GXX_EXE -dumpfullversion -dumpversion).Trim()",
                '$compilerVersion -ne "13.1.0"',
                "$compilerTarget = (& $env:GXX_EXE -dumpmachine).Trim()",
                '$compilerTarget -ne "x86_64-w64-mingw32"',
                "$qtVersion = (& $env:QMAKE_EXE -query QT_VERSION).Trim()",
                '$qtVersion -ne "6.10.2"',
                "$makeBin = [IO.Path]::GetFullPath((Split-Path -Parent $env:MAKE_EXE))",
                "$configuredMingwBin = [IO.Path]::GetFullPath($env:MINGW_BIN)",
                "if ($makeBin -ne $configuredMingwBin)",
                '$expectedCompiler = [IO.Path]::GetFullPath((Join-Path $makeBin "g++.exe"))',
                "$configuredCompiler = [IO.Path]::GetFullPath($env:GXX_EXE)",
                "if ($configuredCompiler -ne $expectedCompiler)",
                '$env:PATH = "$makeBin;$env:PATH"',
                "$resolvedCompilers = @(Get-Command g++.exe -All -CommandType Application -ErrorAction Stop)",
                'if ($resolvedCompilers.Count -eq 0) { throw "No PATH-resolved g++.exe applications were found" }',
                "$canonicalCompilers = @($resolvedCompilers | ForEach-Object { [IO.Path]::GetFullPath($_.Source) })",
                "$actualCompiler = $canonicalCompilers[0]",
                "if ($actualCompiler -ne $expectedCompiler)",
                'if (@($canonicalCompilers | Where-Object { $_ -eq $expectedCompiler }).Count -ne 1)',
                "& g++.exe --version",
                'if ($LASTEXITCODE -ne 0) { throw "PATH-resolved MinGW g++ executable probe failed" }',
                "$makeBin >> $env:GITHUB_PATH",
            ):
                self.assertIn(required_token, verify_block)

            build_block = blocks["Build"]
            for required_token in (
                "& $env:QMAKE_EXE",
                "& $env:MAKE_EXE",
                "& $env:WINDEPLOYQT_EXE",
                'Copy-Item -LiteralPath (Join-Path $env:MINGW_BIN "libgomp-1.dll") -Destination .',
                'Copy-Item -LiteralPath (Join-Path $env:MINGW_BIN "libstdc++-6.dll") -Destination .',
                'Copy-Item -LiteralPath (Join-Path $env:MINGW_BIN "libwinpthread-1.dll") -Destination .',
                'Copy-Item -LiteralPath (Join-Path $env:MINGW_BIN "libgcc_s_seh-1.dll") -Destination .',
                "$env:OPENSSL_CRYPTO_DLLS -split ';'",
                "$env:OPENSSL_SSL_DLLS -split ';'",
                "Copy-Item -LiteralPath $dll -Destination .",
            ):
                self.assertIn(required_token, build_block)
            self.assertNotRegex(build_block, r"(?i)Copy-Item.*lib(?:crypto|ssl)\*")
            self.assertNotIn("WINDEPLOYQT_EXE --version", verify_block)

            print_block = blocks["Print toolchain"]
            for required_token in (
                "$qtVersion = (& $env:QMAKE_EXE -query QT_VERSION).Trim()",
                "$compilerVersion = (& $env:GXX_EXE -dumpfullversion -dumpversion).Trim()",
                'if ($qtVersion -ne "6.10.2") { throw "Print toolchain: expected Qt 6.10.2, observed \'$qtVersion\'" }',
                'if ($compilerVersion -ne "13.1.0") { throw "Print toolchain: expected MinGW 13.1.0, observed \'$compilerVersion\'" }',
                '"TOOLCHAIN_LOG=$toolchainLog" >> $env:GITHUB_ENV',
            ):
                self.assertIn(required_token, print_block)

            upload_block = blocks["Upload toolchain receipt"]
            self.assertIn("name: toolchain-receipt-${{ github.run_id }}", upload_block)
            self.assertIn("if-no-files-found: error", upload_block)

            evidence_block = blocks["Generate single-build release evidence"]
            for required_token in (
                "$CompilerPath = (Get-Command $env:GXX_EXE -CommandType Application -ErrorAction Stop).Source",
                "$CompilerTarget = & $CompilerPath -dumpmachine",
                '--tool-version "compiler=$CompilerVersion|$CompilerTarget"',
            ):
                self.assertIn(required_token, evidence_block)
            self.assertNotIn("ProgramData\\chocolatey\\lib\\mingw", evidence_block)
            self.assertEqual(blocks["Save build artifact"].count("if-no-files-found: error"), 1)

        def assert_linux_policy(text: str) -> None:
            assert_common_fail_closed(text)
            blocks = assert_unique_order(
                text,
                (
                    "Install hash-locked Python dependencies",
                    "Install compiler & Qt",
                    "Install Qt 6.10.2",
                    "Verify required Qt multimedia plugins",
                    "Build",
                    "Copy Qt multimedia plugins",
                    "Create Appimage",
                    "Print toolchain",
                    "Upload toolchain receipt",
                    "Save build artifact",
                ),
            )
            required_directories = "required_directories=(multimedia)"
            required_plugins = ("multimedia/libffmpegmediaplugin.so",)
            verify_block = blocks["Verify required Qt multimedia plugins"]
            copy_block = blocks["Copy Qt multimedia plugins"]
            install_qt_block = blocks["Install Qt 6.10.2"]
            build_block = blocks["Build"]
            generated_flag_contract = (
                "qmake ${{ env.SOURCE_DIR }}/qt/MLVApp.pro",
                "generated_cxxflags=\"$(sed -n 's/^CXXFLAGS[[:space:]]*=[[:space:]]*//p' Makefile | head -n 1)\"",
                '*" -std=c++17 "*) ;;',
                '*) echo "qmake did not generate -std=c++17 for Linux Qt ${QT_VERSION}" >&2; exit 1 ;;',
                '*" -std=c++11 "*) echo "qmake retained conflicting -std=c++11 for Linux Qt ${QT_VERSION}" >&2; exit 1 ;;',
                "make -j8",
            )
            positions = []
            for token in generated_flag_contract:
                self.assertEqual(build_block.count(token), 1)
                positions.append(build_block.index(token))
            self.assertEqual(positions, sorted(positions))
            expected_tool_probes = (
                "command -v qmake",
                "qmake -v",
                "command -v make",
                "make --version",
                "command -v g++",
                "g++ --version",
            )
            for probe in expected_tool_probes:
                self.assertEqual(verify_block.count(probe), 1)
            for block in (verify_block, copy_block):
                self.assertIn("set -euo pipefail", block)
                self.assertIn(required_directories, block)
                for plugin in required_plugins:
                    self.assertIn(plugin, block)
            self.assertIn('test -d "${plugin_root}/${directory}"', verify_block)
            self.assertIn('test -f "${plugin_root}/${plugin}"', verify_block)
            self.assertIn('compiler_major="$(g++ -dumpversion | cut -d. -f1)"', verify_block)
            self.assertIn('if [ "${compiler_major}" != "13" ]; then', verify_block)
            self.assertIn('test -d "${source_directory}"', copy_block)
            self.assertIn('cp -a "${source_directory}/." "${destination_directory}/"', copy_block)
            self.assertIn('test -f "image/usr/plugins/${plugin}"', copy_block)
            self.assertIn(
                'python -m aqt install-qt --outputdir "${QT_OUTPUT_DIR}" linux desktop "${QT_VERSION}" linux_gcc_64 -m qtmultimedia',
                install_qt_block,
            )
            self.assertIn(
                'if [ "${qt_ready}" -ne 1 ]; then echo "aqt Qt install failed or qmake is missing after 3 attempts" >&2; exit 1; fi',
                install_qt_block,
            )

            print_block = blocks["Print toolchain"]
            for required_token in (
                'qt_version="$(qmake -query QT_VERSION)"',
                'compiler_version="$(g++ -dumpfullversion -dumpversion)"',
                'if [ "${qt_version}" != "6.10.2" ]; then',
                'if [ "${compiler_major}" != "13" ]; then',
                'echo "TOOLCHAIN_LOG=${toolchain_log}" >> "${GITHUB_ENV}"',
            ):
                self.assertIn(required_token, print_block)

            upload_block = blocks["Upload toolchain receipt"]
            self.assertIn("name: toolchain-receipt-${{ github.run_id }}", upload_block)
            self.assertIn("if-no-files-found: error", upload_block)
            self.assertEqual(blocks["Save build artifact"].count("if-no-files-found: error"), 1)

        windows = (workflow_dir / "Windows.yml").read_text(encoding="utf-8")
        linux = (workflow_dir / "Linux.yml").read_text(encoding="utf-8")
        assert_windows_policy(windows)
        assert_linux_policy(linux)

        falsifiers = (
            (
                "Windows continue-on-error",
                assert_windows_policy,
                windows.replace(
                    "    - name: Install OpenSSL\n",
                    "    - name: Install OpenSSL\n      continue-on-error: true\n",
                    1,
                ),
            ),
            (
                "Windows masks install failure",
                assert_windows_policy,
                windows.replace("choco install openssl", "choco install openssl || true", 1),
            ),
            (
                "Windows drops executable assertion",
                assert_windows_policy,
                windows.replace("             $env:QMAKE_EXE,\n", "", 1),
            ),
            (
                "Windows does not bind deploy tool to Qt kit",
                assert_windows_policy,
                windows.replace("if ($deployBin -ne $qmakeBin)", "if ($false)", 1),
            ),
            (
                "Windows floats MinGW toolchain",
                assert_windows_policy,
                windows.replace(" qt.tools.win64_mingw1310", "", 1),
            ),
            (
                "Windows drops MinGW readiness bound",
                assert_windows_policy,
                windows.replace(
                    'if (-not $mingwReady) { throw "aqt MinGW install failed or required tools are missing after 3 attempts (exit=$mingwExit)" }',
                    "",
                    1,
                ),
            ),
            (
                "Windows skips compiler version binding",
                assert_windows_policy,
                windows.replace('$compilerVersion -ne "13.1.0"', '$compilerVersion -ne ""', 1),
            ),
            (
                "Windows skips compiler target binding",
                assert_windows_policy,
                windows.replace(
                    '$compilerTarget -ne "x86_64-w64-mingw32"',
                    '$compilerTarget -ne ""',
                    1,
                ),
            ),
            (
                "Windows evidence hashes stale compiler path",
                assert_windows_policy,
                windows.replace(
                    "Get-Command $env:GXX_EXE -CommandType Application",
                    "Get-Command C:\\stale\\g++.exe -CommandType Application",
                    1,
                ),
            ),
            (
                "Windows drops exact compiler assertion",
                assert_windows_policy,
                windows.replace("             $env:GXX_EXE\n", "", 1),
            ),
            (
                "Windows does not bind bare compiler",
                assert_windows_policy,
                windows.replace(
                    "$resolvedCompilers = @(Get-Command g++.exe -All -CommandType Application -ErrorAction Stop)\n",
                    "",
                    1,
                ),
            ),
            (
                "Windows permits ambiguous expected compiler resolution",
                assert_windows_policy,
                windows.replace(
                    'if (@($canonicalCompilers | Where-Object { $_ -eq $expectedCompiler }).Count -ne 1)',
                    "if ($false)",
                    1,
                ),
            ),
            (
                "Windows permits missing artifact",
                assert_windows_policy,
                replace_in_named_step(
                    windows,
                    "Save build artifact",
                    "        if-no-files-found: error\n",
                    "",
                ),
            ),
            (
                "Windows print toolchain skips Qt version assertion",
                assert_windows_policy,
                windows.replace(
                    'if ($qtVersion -ne "6.10.2") { throw "Print toolchain: expected Qt 6.10.2, observed \'$qtVersion\'" }',
                    "",
                    1,
                ),
            ),
            (
                "Windows permits missing toolchain receipt",
                assert_windows_policy,
                replace_in_named_step(
                    windows,
                    "Upload toolchain receipt",
                    "        if-no-files-found: error\n",
                    "",
                ),
            ),
            (
                "Linux disables errexit",
                assert_linux_policy,
                linux.replace("           set -euo pipefail", "           set +e", 1),
            ),
            (
                "Linux masks plugin copy failure",
                assert_linux_policy,
                linux.replace(
                    'cp -a "${source_directory}/." "${destination_directory}/"',
                    'cp -a "${source_directory}/." "${destination_directory}/" || true',
                    1,
                ),
            ),
            (
                "Linux drops packaged plugin assertion",
                assert_linux_policy,
                linux.replace('             test -f "image/usr/plugins/${plugin}"\n', "", 1),
            ),
            (
                "Linux drops compiler version probe",
                assert_linux_policy,
                linux.replace("           g++ --version\n", "", 1),
            ),
            (
                "Linux drops qmake resolution probe",
                assert_linux_policy,
                linux.replace("           command -v qmake\n", "", 1),
            ),
            (
                "Linux permits missing artifact",
                assert_linux_policy,
                replace_in_named_step(
                    linux,
                    "Save build artifact",
                    "        if-no-files-found: error\n",
                    "",
                ),
            ),
            (
                "Linux print toolchain skips Qt version assertion",
                assert_linux_policy,
                linux.replace(
                    'if [ "${qt_version}" != "6.10.2" ]; then',
                    "if false; then",
                    1,
                ),
            ),
            (
                "Linux permits missing toolchain receipt",
                assert_linux_policy,
                replace_in_named_step(
                    linux,
                    "Upload toolchain receipt",
                    "        if-no-files-found: error\n",
                    "",
                ),
            ),
        )
        for label, assertion, falsified in falsifiers:
            with self.subTest(falsifier=label):
                with self.assertRaises(AssertionError):
                    assertion(falsified)

    def test_macos_release_runners_are_supported_and_architecture_explicit(self) -> None:
        workflow_dir = ROOT / ".github" / "workflows"
        intel_workflow = (workflow_dir / "macOS-Intel.yml").read_text(encoding="utf-8")
        arm_workflow = (workflow_dir / "macOS-Arm64.yml").read_text(encoding="utf-8")

        self.assertIn("runs-on: macos-15-intel", intel_workflow)
        self.assertIn("runs-on: macos-15", arm_workflow)
        self.assertNotRegex(
            intel_workflow + arm_workflow,
            r"runs-on:\s*macos-(?:13|14)(?:\s|$)",
            "retired or deprecated macOS labels must not silently queue or encode the next outage",
        )

    def test_qt_opengl_headers_and_cpu_feature_probe_are_architecture_portable(self) -> None:
        qt_dir = ROOT / "platform" / "qt"
        project = (qt_dir / "MLVApp.pro").read_text(encoding="utf-8")
        target_line = "DEFINES += WINVER=0x0601 _WIN32_WINNT=0x0601"

        def assert_windows_target_is_scoped_and_unique(project_text: str) -> None:
            windows_marker = "# Windows, standard use with standard Qt download."
            self.assertIn(windows_marker, project_text)
            marker_offset = project_text.index(windows_marker) + len(windows_marker)
            block_match = re.search(r"(?m)^win32\{\s*$", project_text[marker_offset:])
            self.assertIsNotNone(block_match, "the Windows compiler-settings block is missing")
            assert block_match is not None
            block_start = marker_offset + block_match.start()
            depth = 0
            block_end = None
            for offset, line in enumerate(project_text[block_start:].splitlines(keepends=True)):
                code = line.split("#", 1)[0]
                for char in code:
                    if char == "{":
                        depth += 1
                    elif char == "}":
                        depth -= 1
                        if depth == 0:
                            block_end = block_start + sum(
                                len(part)
                                for part in project_text[block_start:].splitlines(keepends=True)[: offset + 1]
                            )
                            break
                if block_end is not None:
                    break
            self.assertIsNotNone(block_end, "the Windows compiler-settings block is unbalanced")
            assert block_end is not None
            windows_section = project_text[block_start:block_end]
            self.assertIn(
                target_line,
                windows_section,
                "the Windows 7 target must remain inside the Windows compiler-settings section",
            )
            active_target_lines = [
                line.split("#", 1)[0].strip()
                for line in project_text.splitlines()
                if re.search(r"\b(?:WINVER|_WIN32_WINNT)\b", line.split("#", 1)[0])
            ]
            self.assertEqual(
                active_target_lines,
                [target_line],
                "no conflicting, split, or cross-platform Windows target definition is allowed",
            )

        assert_windows_target_is_scoped_and_unique(project)
        with self.assertRaises(AssertionError):
            assert_windows_target_is_scoped_and_unique(
                project + "\nDEFINES += WINVER=0x0A00 _WIN32_WINNT=0x0A00\n"
            )
        with self.assertRaises(AssertionError):
            assert_windows_target_is_scoped_and_unique(
                project.replace(f"    {target_line}\n", "", 1).replace(
                    "# Build-time git SHA for CrashForensics run-metadata stamp.",
                    f"{target_line}\n# Build-time git SHA for CrashForensics run-metadata stamp.",
                    1,
                )
            )
        user_guide = (ROOT / "docs" / "01-user-guide.md").read_text(encoding="utf-8")
        self.assertIn("| Windows | Windows 7, 64-bit | 64-bit only |", user_guide)
        for source_path in sorted(qt_dir.rglob("*")):
            if source_path.suffix.lower() not in {".h", ".hpp", ".cpp", ".cc"}:
                continue
            source = source_path.read_text(encoding="utf-8")
            self.assertNotRegex(
                source,
                r"(?m)^\s*#\s*include\s*<QtOpenGL(?:Widgets)?/",
                f"{source_path.relative_to(ROOT)} must use Qt5/Qt6-compatible generic OpenGL headers",
            )

        portable_headers = {
            "GpuDisplayViewport.h": (
                "#include <QOpenGLShaderProgram>",
                "#include <QOpenGLTexture>",
                "#include <QOpenGLWidget>",
            ),
            "GpuDisplayWindow.h": (
                "#include <QOpenGLShaderProgram>",
                "#include <QOpenGLTexture>",
                "#include <QOpenGLWindow>",
            ),
        }
        for relative_path, required_includes in portable_headers.items():
            source = (qt_dir / relative_path).read_text(encoding="utf-8")
            for required_include in required_includes:
                self.assertIn(required_include, source)

        crash_forensics = (qt_dir / "CrashForensics.cpp").read_text(encoding="utf-8")
        cpu_guard = re.search(
            r"(?ms)^#if defined\(__GNUC__\) && \(defined\(__i386__\) \|\| defined\(__x86_64__\)\)\s*$"
            r"(?P<body>.*?)"
            r"^#endif\s*$",
            crash_forensics,
        )
        self.assertIsNotNone(
            cpu_guard,
            "GCC/Clang x86 CPU-feature builtins must stay compile-time guarded off ARM",
        )
        assert cpu_guard is not None
        guarded_builtins = re.findall(r"\b__builtin_cpu_(?:init|supports)\b", cpu_guard.group("body"))
        self.assertEqual(
            len(guarded_builtins),
            5,
            "the x86 guard must contain cpu init plus all four feature probes",
        )
        outside_guard = crash_forensics[: cpu_guard.start()] + crash_forensics[cpu_guard.end() :]
        self.assertNotRegex(
            outside_guard,
            r"\b__builtin_cpu_(?:init|supports)\b",
            "no x86 CPU builtin may remain reachable on ARM outside the architecture guard",
        )

    def test_dualiso_histogram_match_has_one_checked_reachable_implementation(self) -> None:
        source = (ROOT / "src" / "mlv" / "llrawproc" / "dualiso.c").read_text(
            encoding="utf-8"
        )
        llrawproc_source = (
            ROOT / "src" / "mlv" / "llrawproc" / "llrawproc.c"
        ).read_text(encoding="utf-8")
        self.assertNotIn(
            "static int _match_exposures(",
            source,
            "the unreachable pre-2025 matcher must not reintroduce unsafe duplicate arithmetic",
        )
        self.assertEqual(source.count("static int match_by_histogram("), 1)
        self.assertEqual(source.count("static int match_exposures("), 1)
        self.assertEqual(source.count("static int dualiso_checked_histogram_geometry("), 1)
        self.assertEqual(source.count("static int dualiso_checked_full20_frame_geometry("), 1)
        self.assertIn("checked_pixels > (size_t)INT_MAX", source)
        self.assertIn("checked_samples > (size_t)INT_MAX", source)
        self.assertIn("hi_n < highlight_capacity", source)
        self.assertIn("if (hi_n >= highlight_capacity) break;", source)
        self.assertIn("if (n == 0) return 0;", source)
        self.assertIn("if (!match_by_histogram(raw_info,", source)
        self.assertGreaterEqual(
            source.count("dualiso_checked_full20_frame_geometry(raw_info,"), 3
        )
        self.assertIn("*black_delta > INT_MAX / 64", source)
        self.assertIn("(double)white - (double)black + (double)_black_delta", source)
        self.assertIn("raw_info.pitch != raw_info.width", source)
        self.assertIn("interp_method == 0 && threads <= 0", source)
        self.assertIn("raw_info.cfa_pattern == 0x01000201", source)
        self.assertIn("if (num < 2)", source)
        self.assertIn("if (final_blend_result < 0)", source)
        self.assertIn("white - black >= 16383u * 64u", source)
        self.assertIn("raw_info.width < 33 || raw_info.height < 33", source)
        self.assertIn("llrawproc_checked_14bit_frame_extents(", llrawproc_source)
        self.assertNotIn("override_w * override_h * 14 / 8", llrawproc_source)
        self.assertNotIn("raw_info->width * raw_info->height * 14 / 8", llrawproc_source)
        self.assertIn("const int dual_iso_recon_ok =", llrawproc_source)
        self.assertIn("if (!dual_iso_recon_ok)", llrawproc_source)
        self.assertIn(
            "llrawproc_worker_capture_dual_iso_failure_backup(", llrawproc_source
        )
        self.assertIn("return 0;", llrawproc_source)

    def test_release_sources_remain_cxx14_and_c_memory_portable(self) -> None:
        for source_root in (ROOT / "src", ROOT / "platform" / "qt"):
            for source_path in sorted(source_root.rglob("*")):
                if source_path.suffix.lower() not in {".h", ".hh", ".hpp", ".c", ".cc", ".cpp", ".cxx"}:
                    continue
                source = source_path.read_text(encoding="utf-8", errors="replace")
                self.assertNotRegex(
                    source,
                    r"\bstd::(?:gcd|lcm)\b",
                    f"{source_path.relative_to(ROOT)} must remain compatible with the C++14 release target",
                )

        pattern_noise = (ROOT / "src" / "mlv" / "llrawproc" / "patternnoise.c").read_text(
            encoding="utf-8"
        )

        def assert_pattern_noise_end_label_is_c99(source: str) -> None:
            self.assertEqual(
                len(re.findall(r"(?m)^end:[ \t]*;[ \t]*$", source)),
                1,
                "pattern-noise cleanup must retain the explicit C99 null statement after its end label",
            )
            self.assertNotRegex(
                source,
                r"(?ms)^end:[ \t]*(?:/\*.*?\*/[ \t]*)?\r?\n(?:[ \t]*\r?\n|[ \t]*/\*.*?\*/[ \t]*\r?\n)*[ \t]*\}",
                "the pattern-noise end label must never become an empty label before the function close",
            )

        assert_pattern_noise_end_label_is_c99(pattern_noise)
        with self.assertRaises(AssertionError):
            assert_pattern_noise_end_label_is_c99(
                pattern_noise.replace("end: ;\n}", "end:\n/* no statement */\n\n}", 1)
            )

        batch_types_path = ROOT / "src" / "batch" / "BatchTypes.h"
        batch_types = batch_types_path.read_text(encoding="utf-8")
        rendered_video_plan_path = ROOT / "src" / "batch" / "BatchRenderedVideoPlan.h"
        rendered_video_plan = rendered_video_plan_path.read_text(encoding="utf-8")
        self.assertLess(len(batch_types.splitlines()), 1500)
        self.assertNotIn("#include <QDir>", batch_types)
        self.assertNotIn("#include <QRegularExpression>", batch_types)
        self.assertIn("BatchRenderedVideoCodec", rendered_video_plan)
        self.assertIn("BatchRenderedVideoJobPlan", rendered_video_plan)
        rendered_video_implementation = rendered_video_plan_path.with_suffix(".cpp").read_text(encoding="utf-8")
        self.assertRegex(
            rendered_video_implementation,
            r"(?s)while\( remainder != 0 \).*?divisor % remainder.*?divisor = remainder.*?remainder = next",
            "rendered-video aspect reduction must retain a C++14-compatible Euclidean divisor",
        )

        frame_caching = (ROOT / "src" / "mlv" / "frame_caching.c").read_text(encoding="utf-8")
        self.assertRegex(
            frame_caching,
            r"(?m)^#include <string\.h>$",
            "the C frame cache must declare memcpy/memset on Linux and macOS",
        )
        self.assertIn("memcpy(", frame_caching)
        self.assertIn("memset(", frame_caching)

    def test_console_frame_cache_linkage_has_processed8_invalidation_provider(self) -> None:
        console_project = (ROOT / "tests" / "console" / "console_tests.pro").read_text(
            encoding="utf-8"
        )
        links_frame_cache = "src/mlv/frame_caching.c" in console_project
        links_video_mlv = "src/mlv/video_mlv.c" in console_project

        if links_frame_cache and not links_video_mlv:
            self.assertIn(
                "tests/console/stubs/pipeline_stubs.cpp",
                console_project,
                "console_tests must link its test-only providers when video_mlv.c is absent",
            )
            pipeline_stubs = (
                ROOT / "tests" / "console" / "stubs" / "pipeline_stubs.cpp"
            ).read_text(encoding="utf-8")
            provider = re.search(
                r"(?s)void\s+mlvInvalidateProcessed8PrefetchCache\s*\(\s*mlvObject_t\s*\*\s*video\s*\)"
                r"\s*\{(?P<body>.*?)^\}",
                pipeline_stubs,
                flags=re.MULTILINE,
            )
            self.assertIsNotNone(
                provider,
                "frame_caching.c requires a processed8 invalidation provider in console_tests",
            )
            assert provider is not None
            provider_body = provider.group("body")

            expected_scalars = {
                "current_processed_frame_8bit_active": "0",
                "current_processed_frame_8bit_signature": "0",
                "current_processed_frame_8bit": "0",
                "current_processed_frame_8bit_threads": "0",
                "processed_8bit_cache_next_slot": "0",
                "processed_8bit_cache_unit_size": "0",
                "processed8_prefetch_snapshot_dirty": "1",
            }
            for field, value in expected_scalars.items():
                self.assertRegex(
                    provider_body,
                    rf"\bvideo->{field}\s*=\s*{value}\s*;",
                    f"console processed8 provider must set {field} to {value}",
                )

            expected_arrays = {
                "processed_8bit_cache_active",
                "processed_8bit_cache_frame",
                "processed_8bit_cache_threads",
                "processed_8bit_cache_signature",
                "processed_8bit_cache_scale",
                "processed_8bit_cache_phase4b_path",
                "processed_8bit_cache_phase4b_y_crop_rows",
                "processed_8bit_cache_state",
                "processed_8bit_cache_prefetched",
                "processed_8bit_cache_generation",
            }
            observed_arrays = set(
                re.findall(
                    r"std::memset\(video->(processed_8bit_cache_[a-z0-9_]+),\s*0,\s*"
                    r"sizeof\(video->\1\)\s*\)\s*;",
                    provider_body,
                )
            )
            self.assertEqual(
                observed_arrays,
                expected_arrays,
                "console processed8 provider must mirror exactly the synchronous slot arrays",
            )
            self.assertNotRegex(
                provider_body,
                r"pthread_|video->processed8_prefetch_(?:generation|request|thread|worker|stop)",
                "async prefetch synchronization and generation behavior belongs to pipeline tests",
            )

    def test_release_processing_stores_and_gpu_stubs_are_platform_portable(self) -> None:
        raw_processing = (ROOT / "src" / "processing" / "raw_processing.c").read_text(
            encoding="utf-8"
        )
        self.assertRegex(
            raw_processing,
            r"(?s)static inline void agx_store_float_triplet_fast\(.*?float \* const pix0,"
            r".*?\*pix0 = \(float\)\(uint16_t\)LIMIT16\(out_r\);"
            r".*?\*pix1 = \(float\)\(uint16_t\)LIMIT16\(out_g\);"
            r".*?\*pix2 = \(float\)\(uint16_t\)LIMIT16\(out_b\);",
            "the AgX gradient path must clamp and retain 16-bit quantization through float pointers",
        )
        self.assertNotRegex(
            raw_processing,
            r"(?s)agx_store_float_triplet_fast\(.*?agx_store_u16_fast\(",
            "the float writer must clamp before conversion instead of inheriting the unsafe fast cast",
        )
        self.assertIn(
            "agx_store_float_triplet_fast(agx_out_r, agx_out_g, agx_out_b, "
            "&pixg[0], &pixg[1], &pixg[2]);",
            raw_processing,
        )
        self.assertNotIn(
            "agx_store_u16_triplet_fast(agx_out_r, agx_out_g, agx_out_b, "
            "&pixg[0], &pixg[1], &pixg[2]);",
            raw_processing,
            "float gradient storage must never be passed to a uint16_t writer",
        )

        llrawproc = (ROOT / "src" / "mlv" / "llrawproc" / "llrawproc.c").read_text(
            encoding="utf-8"
        )
        non_windows = llrawproc.split(
            "#else\nstatic int llrawproc_gpu_export_backend_available", 1
        )[1].split("#endif\n\nstatic int llrawproc_worker_copy_pixel_map", 1)[0]
        for symbol in ("llrpGpuPlaybackReconPreuploadFrame",):
            self.assertRegex(
                non_windows,
                rf"(?s)int {symbol}\([^;]*?\)\s*\{{.*?return 0;\s*\}}",
                f"{symbol} must fail closed at the non-Windows llrawproc API boundary",
            )

        # llrpGpuPlaybackReconGetLastPreuploadStatus was REMOVED from the public API, not
        # merely from this fallback. It read an ambient MLV_THREAD_LOCAL written on
        # whichever thread called the GPU backend, so on the render thread it returned that
        # thread's own untouched zeros -- which is why async_h2d_available sat at 0 across
        # 1076 telemetry frames. The status now travels out through
        # llrpGpuPlaybackReconTiming_t.preupload, with the call.
        #
        # This pin exists to keep the public API COMPLETE on non-Windows. A symbol that
        # exists on no platform needs no fail-closed stub, so the assertion goes with it --
        # and the check below keeps that honest: if the symbol ever returns to the header,
        # the fallback must carry it again.
        header = (ROOT / "src" / "mlv" / "llrawproc" / "llrawproc.h").read_text(
            encoding="utf-8"
        )
        if "llrpGpuPlaybackReconGetLastPreuploadStatus" in header:
            self.assertRegex(
                non_windows,
                r"(?s)int llrpGpuPlaybackReconGetLastPreuploadStatus\([^;]*?\)\s*\{"
                r".*?if\(status\) memset\(status, 0, sizeof\(\*status\)\);.*?return 0;\s*\}",
                "unavailable preupload telemetry must be fully initialized before returning",
            )

    def test_async_preupload_tokens_and_display_timing_use_shared_boundaries(self) -> None:
        source = (ROOT / "src/mlv/llrawproc/llrawproc.c").read_text(encoding="utf-8")
        render = (ROOT / "platform/qt/RenderFrameThread.cpp").read_text(encoding="utf-8")
        self.assertNotIn("llrpGpuPlaybackReconPreuploadFrame(", render)
        # ASYNC-H2D-FRAME-BINDING-1 hardening: the ambient current-frame accessor is
        # read exactly once (gpu_playback_current_frame_index) and threaded explicitly
        # into every consuming path below it, rather than re-read at each call site.
        self.assertRegex(source, r"(?s)if \(gpu_playback_prepare_only_allowed\)\s*\{\s*"
                         r"/\*.*?\*/\s*(?:if \(!g_open_gl_recon_route\)\s*)?"
                         r"\(void\)llrpGpuPlaybackReconPreuploadFrame\(\s*"
                         r"gpu_playback_current_frame_index,\s*gpu_playback_input,\s*raw_image_size\);")
        for call in ("preupload_frame", "run_preuploaded"):
            with self.subTest(call=call):
                self.assertRegex(source, rf"g->{call}\(g->backend,\s*frame_token,")
        # The deterministic observer shares the same token admission as upload
        # and reconstruction; it must not introduce a separate frame-zero rule.
        self.assertEqual(3, source.count("llrpGpuPlaybackReconFrameToken(frame_id)"))
        self.assertNotIn("&& frame_id != 0", source)
        for filename in ("GpuDisplayViewport.cpp", "GpuDisplayWindow.cpp"):
            with self.subTest(adapter=filename):
                adapter = (ROOT / "platform/qt" / filename).read_text(encoding="utf-8")
                self.assertEqual(1, adapter.count("*timing = llrpGpuPlaybackReconCombineTiming("))
                self.assertIn("&reconTiming, amazeTiming.available, amazeTiming.uploadMs,", adapter)
                self.assertIn("amazeTiming.kernelMs, amazeTiming.downloadMs, amazeTiming.totalMs);", adapter)

    def test_dependency_updates_and_private_security_reporting_are_bounded(self) -> None:
        dependabot = (ROOT / ".github" / "dependabot.yml").read_text(encoding="utf-8")
        update_blocks = re.split(r"(?m)^  - package-ecosystem:\s*", dependabot)[1:]
        self.assertEqual(len(update_blocks), 2, "Dependabot must expose exactly two bounded ecosystems")

        observed_updates: dict[str, dict[str, str]] = {}
        for block in update_blocks:
            ecosystem_match = re.match(r'["\']?([^"\'\r\n]+)["\']?\r?\n', block)
            self.assertIsNotNone(ecosystem_match)
            assert ecosystem_match is not None
            ecosystem = ecosystem_match.group(1)

            def required_field(pattern: str, label: str) -> str:
                match = re.search(pattern, block, flags=re.MULTILINE)
                self.assertIsNotNone(match, f"{ecosystem} is missing {label}")
                assert match is not None
                return match.group(1)

            directory_match = re.search(
                r'^    directory:\s*["\']?([^"\'\r\n]+)', block, flags=re.MULTILINE
            )
            directories_match = re.search(
                r"(?ms)^    directories:\s*\r?\n(?P<body>(?:      - [^\r\n]+\r?\n)+)",
                block,
            )
            self.assertNotEqual(
                directory_match is not None,
                directories_match is not None,
                f"{ecosystem} must use exactly one directory form",
            )
            if directory_match is not None:
                directories = (directory_match.group(1),)
            else:
                assert directories_match is not None
                directories = tuple(
                    value.strip().strip('"\'')
                    for value in re.findall(r"(?m)^      - ([^\r\n]+)$", directories_match.group("body"))
                )

            observed_updates[ecosystem] = {
                "directories": directories,
                "interval": required_field(r'^      interval:\s*["\']?([^"\'\r\n]+)', "interval"),
                "day": required_field(r'^      day:\s*["\']?([^"\'\r\n]+)', "schedule day"),
                "time": required_field(r'^      time:\s*["\']?([^"\'\r\n]+)', "schedule time"),
                "limit": required_field(r"^    open-pull-requests-limit:\s*([0-9]+)", "PR limit"),
                "group": required_field(r"^    groups:\r?\n      ([A-Za-z0-9_-]+):", "update group"),
                "compiler_ignore": bool(
                    re.search(r'^      - dependency-name:\s*"pip-tools"\s*$', block, flags=re.MULTILINE)
                ),
            }
            self.assertIn(
                '        patterns:\n          - "*"',
                block.replace("\r\n", "\n"),
                f"{ecosystem} must group every dependency",
            )
            self.assertIn(
                '        update-types:\n          - "minor"\n          - "patch"',
                block.replace("\r\n", "\n"),
                f"{ecosystem} must bound grouped updates to minor and patch versions",
            )

        self.assertEqual(
            observed_updates,
            {
                "github-actions": {
                    "directories": ("/",),
                    "interval": "weekly",
                    "day": "monday",
                    "time": "06:00",
                    "limit": "2",
                    "group": "routine-actions",
                    "compiler_ignore": False,
                },
                "pip": {
                    "directories": ("/.github/requirements", "/tools/agent-bridge"),
                    "interval": "weekly",
                    "day": "tuesday",
                    "time": "06:00",
                    "limit": "2",
                    "group": "routine-python",
                    "compiler_ignore": True,
                },
            },
        )
        self.assertNotIn(
            "/",
            observed_updates["pip"]["directories"],
            "the repository root is not a supported pip dependency surface",
        )

        security_policy = (ROOT / "SECURITY.md").read_text(encoding="utf-8")
        self.assertIn(
            "https://github.com/layibabalola/MLV-App/security/advisories/new",
            security_policy,
        )
        self.assertRegex(
            security_policy,
            r"(?i)do not open a public issue",
            "vulnerability reports must use the private advisory channel",
        )

    def test_release_playback_profile_wrapper_pins_windows_qpa(self) -> None:
        script = ROOT / "tools" / "profiling" / "run-release-playback-profile.ps1"
        text = script.read_text(encoding="utf-8")
        self.assertIn('$env:QT_QPA_PLATFORM = "windows"', text)
        self.assertIn("QT_QPA_PLATFORM_PLUGIN_PATH", text)
        self.assertIn("qwindows.dll", text)
        self.assertIn("platform\\qt\\build-release\\release\\MLVApp.exe", text)
        self.assertIn('[Alias("Input")]', text)
        self.assertIn("[string]$ClipPath", text)
        self.assertNotIn("[string]$Input", text)
        self.assertNotIn('$env:QT_QPA_PLATFORM = "offscreen"', text)

    def test_policy_verifier_catches_runtime_auto_trigger_signal_drift(self) -> None:
        repo = self.init_repo()
        package_dir = repo / "tools" / "repo_hygiene"
        package_dir.mkdir(parents=True)
        (package_dir / "core.py").write_text("# verifier sample\n", encoding="utf-8")
        shutil.copy(ROOT / "tools" / "repo_hygiene" / "test_repo_hygiene.py", package_dir / "test_repo_hygiene.py")
        config_path = repo / "tools" / "repo-hygiene" / "hygiene.config.json"
        config = json.loads(config_path.read_text(encoding="utf-8"))
        config["closeout"]["auto_trigger"]["signals"] = ["dirty_current_work"]
        config_path.write_text(json.dumps(config, indent=2), encoding="utf-8")
        result = verify_policy(repo)
        self.assertFalse(result["ok"])
        self.assertTrue(any("closeout.auto_trigger.signals" in failure for failure in result["failures"]))
        config["closeout"]["auto_trigger"]["signals"] = load_config(ROOT)["closeout"]["auto_trigger"]["signals"]
        config_path.write_text(json.dumps(config, indent=2), encoding="utf-8")
        contract_path = repo / "tools" / "repo-hygiene" / "closeout.contract.json"
        contract = json.loads(contract_path.read_text(encoding="utf-8"))
        contract["states"] = ["approved"]
        contract_path.write_text(json.dumps(contract, indent=2), encoding="utf-8")
        result = verify_policy(repo)
        self.assertFalse(result["ok"])
        self.assertTrue(any("contract.states" in failure for failure in result["failures"]))

    def test_candidate_ids_are_stable_and_do_not_require_raw_paths(self) -> None:
        first = stable_id("orphan-dir", {"path": "C:/repo/.claude/worktrees/tmp"})
        second = stable_id("orphan-dir", {"path": "C:/repo/.claude/worktrees/tmp"})
        self.assertEqual(first, second)
        self.assertTrue(first.startswith("orphan-dir:"))
        self.assertNotIn("C:/repo", first)

    def test_reparse_helper_returns_boolean_on_platform_branch(self) -> None:
        self.assertIsInstance(is_reparse_point(ROOT), bool)

    def test_dirty_file_triage_recommends_generated_and_commit_groups(self) -> None:
        config = load_config(ROOT)
        generated = dirty_recommendation(".claude-state/profiling/run.json", config, [], "codex/hygiene")
        source = dirty_recommendation("tools/repo_hygiene/core.py", config, ["tools/repo_hygiene/core.py"], "codex/hygiene")
        self.assertEqual(generated[0], "ignore/generated")
        self.assertGreaterEqual(generated[1], 0.8)
        self.assertIn(source[0], {"commit", "split"})
        self.assertGreaterEqual(source[1], 0.65)

    def test_scan_emits_structured_artifacts_and_dirty_group_candidate(self) -> None:
        repo = self.init_repo()
        (repo / "tools" / "repo_hygiene").mkdir(parents=True)
        (repo / "tools" / "repo_hygiene" / "core.py").write_text("print('dirty')\n", encoding="utf-8")
        result = run_scan(repo)
        run_dir = Path(result["run_dir"])
        self.assertTrue((run_dir / "facts.json").exists())
        self.assertTrue((run_dir / "plan.json").exists())
        self.assertTrue((run_dir / "result.json").exists())
        self.assertTrue((run_dir / "summary.md").exists())
        plan = json.loads((run_dir / "plan.json").read_text(encoding="utf-8"))
        self.assertEqual(plan["schema_version"], "1.0")
        self.assertIn("policy_hash", plan)
        dirty = [c for c in plan["candidates"] if c["kind"] == "dirty-group"]
        self.assertTrue(dirty)
        self.assertIn("evidence_hash", dirty[0])
        self.assertEqual(dirty[0]["decision"], "retain")

    def test_cli_scan_works_from_path_with_spaces_and_bang(self) -> None:
        repo = self.init_repo()
        spaced = self.tempdir / "path with space !"
        repo.rename(spaced)
        cli = ROOT / "tools" / "repo-hygiene" / "hygiene.py"
        result = subprocess.run(
            [
                sys.executable,
                str(cli),
                "--repo-root",
                str(spaced),
                "scan",
                "--no-write-artifacts",
                "--trust-local-base",
                "--json",
            ],
            cwd=str(ROOT),
            text=True,
            capture_output=True,
            timeout=30,
        )
        self.assertIn(result.returncode, {0, 1}, result.stderr)
        self.assertIn('"schema_version"', result.stdout)
        self.assertFalse((spaced / ".claude-state" / "repo-hygiene").exists())

    def test_orphan_source_like_directory_is_manual_only(self) -> None:
        repo = self.init_repo()
        orphan = repo / ".claude" / "worktrees" / "orphan-source"
        orphan.mkdir(parents=True)
        (orphan / "main.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
        scan = run_scan(repo)
        candidate = next(
            c for c in scan["plan"]["candidates"] if c["kind"] == "orphan-dir" and c.get("path") == str(orphan.resolve())
        )
        self.assertEqual(candidate["risk_tier"], "R4")
        self.assertNotIn("orphan_quarantine", candidate["allowed_actions"])
        self.assertIn("source-like", candidate["never_allowed_reason"])

    def test_generated_report_apply_uses_candidate_id_and_revalidates_evidence(self) -> None:
        repo = self.init_repo()
        config = load_config(repo)
        config_path = repo / "tools" / "repo-hygiene" / "hygiene.config.json"
        config.pop("policy_hash", None)
        config["thresholds"]["generated_run_retention_days"] = 0
        config["thresholds"]["generated_run_keep_latest"] = 0
        config_path.write_text(json.dumps(config, indent=2), encoding="utf-8")
        old_run = repo / ".claude-state" / "repo-hygiene" / "runs" / "old-run"
        old_run.mkdir(parents=True)
        (old_run / "summary.md").write_text("old\n", encoding="utf-8")
        os.utime(old_run, (time.time() - 3600, time.time() - 3600))
        scan = run_scan(repo)
        candidate = next(
            c for c in scan["plan"]["candidates"] if c["kind"] == "generated-report" and c.get("path") == str(old_run.resolve())
        )
        with self.assertRaisesRegex(HygieneError, "expected-evidence-hash is required"):
            run_apply(
                repo,
                candidate_id=candidate["id"],
                action_id="repo_hygiene_prune_old_runs",
            )
        (old_run / "extra.txt").write_text("changed\n", encoding="utf-8")
        with self.assertRaisesRegex(HygieneError, "evidence hash changed before apply"):
            run_apply(
                repo,
                candidate_id=candidate["id"],
                action_id="repo_hygiene_prune_old_runs",
                expected_evidence_hash=candidate["evidence_hash"],
            )
        scan = run_scan(repo)
        candidate = next(
            c for c in scan["plan"]["candidates"] if c["kind"] == "generated-report" and c.get("path") == str(old_run.resolve())
        )
        result = run_apply(
            repo,
            candidate_id=candidate["id"],
            action_id="repo_hygiene_prune_old_runs",
            expected_evidence_hash=candidate["evidence_hash"],
        )
        self.assertEqual(result["result"]["status"], "applied")
        self.assertFalse(old_run.exists())

    def prunable_run(self, repo: Path) -> Path:
        """A generated-report candidate (retention 0) with a nested file, every time an hour in the past."""
        config_path = repo / "tools" / "repo-hygiene" / "hygiene.config.json"
        config = json.loads(config_path.read_text(encoding="utf-8"))
        config["thresholds"]["generated_run_retention_days"] = 0
        config["thresholds"]["generated_run_keep_latest"] = 0
        config_path.write_text(json.dumps(config, indent=2), encoding="utf-8")
        old_run = repo / ".claude-state" / "repo-hygiene" / "runs" / "old-run"
        (old_run / "sub").mkdir(parents=True)
        (old_run / "summary.md").write_text("old\n", encoding="utf-8")
        (old_run / "sub" / "facts.json").write_text("{}\n", encoding="utf-8")
        past = time.time() - 3600
        for path in [old_run / "summary.md", old_run / "sub" / "facts.json", old_run / "sub", old_run]:
            os.utime(path, (past, past))
        return old_run

    def generated_candidate(self, repo: Path, old_run: Path) -> dict:
        found = hygiene_core.build_generated_report_candidates(repo, load_config(repo), "probe")
        return next(c for c in found if c["path"] == str(old_run.resolve()))

    def test_generated_report_apply_accepts_unchanged_evidence_as_the_clock_moves(self) -> None:
        # REPO-HYGIENE-APPLY-EVIDENCE-HASH-FLAKE-1: the hash held round(age_days, 3), which flips 43.2 s after the last
        # change and every 86.4 s after that, so a slow host was refused with nothing changed.
        repo = self.init_repo()
        old_run = self.prunable_run(repo)
        changed_at = old_run.stat().st_mtime
        with patch.object(hygiene_core.time, "time", return_value=changed_at + 43.0):
            scanned = run_scan(repo)
        candidate = next(c for c in scanned["plan"]["candidates"] if c.get("path") == str(old_run.resolve()))
        with patch.object(hygiene_core.time, "time", return_value=changed_at + 43.4):
            result = run_apply(
                repo,
                candidate_id=candidate["id"],
                action_id="repo_hygiene_prune_old_runs",
                expected_evidence_hash=candidate["evidence_hash"],
            )
        self.assertEqual(result["result"]["status"], "applied")
        self.assertFalse(old_run.exists())

    def test_generated_report_apply_refuses_every_change_to_the_candidate(self) -> None:
        def same_size_rewrite(run: Path) -> None:
            (run / "summary.md").write_text("new\n", encoding="utf-8")

        def nested_same_size_rewrite(run: Path) -> None:
            (run / "sub" / "facts.json").write_text("[]\n", encoding="utf-8")

        def changed_size(run: Path) -> None:
            path = run / "summary.md"
            before = path.stat().st_mtime_ns
            path.write_text("old and longer\n", encoding="utf-8")
            os.utime(path, ns=(before, before))

        def nested_directory(run: Path) -> None:
            (run / "sub" / "empty").mkdir()

        def rewrite_and_restore_mtime(run: Path) -> None:
            path = run / "sub" / "facts.json"
            before = path.stat().st_mtime_ns
            path.write_text("[]\n", encoding="utf-8")
            os.utime(path, ns=(before, before))

        rows = {
            "changed file, same size": same_size_rewrite,
            "changed nested file, same size": nested_same_size_rewrite,
            "changed size": changed_size,
            "added file": lambda run: (run / "extra.txt").write_text("", encoding="utf-8"),
            "added nested directory": nested_directory,
            "removed file": lambda run: (run / "summary.md").unlink(),
            "renamed file": lambda run: (run / "summary.md").rename(run / "summary2.md"),
            "changed file mtime": lambda run: os.utime(run / "summary.md", (1_700_000_000, 1_700_000_000)),
            "rewritten nested file with its mtime put back": rewrite_and_restore_mtime,
            "changed nested directory mtime": lambda run: os.utime(run / "sub", (1_700_000_000, 1_700_000_000)),
            "changed directory mtime": None,
        }
        repo = self.init_repo()
        old_run = self.prunable_run(repo)
        facts = run_scan(repo)["facts"]
        now = time.time()
        for label, change in rows.items():
            with self.subTest(change=label):
                shutil.rmtree(old_run, ignore_errors=True)  # already gone if the row before was wrongly accepted
                self.prunable_run(repo)
                stamp = old_run.stat().st_mtime_ns
                # The clock is held still, and the directory time is put back, so only the named change can refuse.
                with patch.object(hygiene_core.time, "time", return_value=now), patch.object(
                    hygiene_core, "build_facts", return_value=facts
                ):
                    candidate = self.generated_candidate(repo, old_run)
                    self.assertEqual(candidate["evidence_hash"], self.generated_candidate(repo, old_run)["evidence_hash"])
                    if change is None:
                        os.utime(old_run, ns=(stamp, stamp - 1_000_000_000))
                    else:
                        change(old_run)
                        os.utime(old_run, ns=(stamp, stamp))
                    with self.assertRaisesRegex(HygieneError, "evidence hash changed before apply"):
                        run_apply(
                            repo,
                            candidate_id=candidate["id"],
                            action_id="repo_hygiene_prune_old_runs",
                            expected_evidence_hash=candidate["evidence_hash"],
                        )
                self.assertTrue(old_run.exists())

    def test_no_candidate_kind_hashes_the_clock_the_cwd_or_a_stash_position(self) -> None:
        repo = self.init_repo()
        self.prunable_run(repo)
        orphan = repo / ".claude" / "worktrees" / "orphan"
        orphan.mkdir(parents=True)
        (orphan / "data.bin").write_text("x\n", encoding="utf-8")
        linked = self.tempdir / "linked"
        git(repo, "worktree", "add", str(linked), "-b", "linked")
        (repo / "README.md").write_text("stashed\n", encoding="utf-8")
        git(repo, "stash", "push", "-m", "first", "--", "README.md")
        stash_sha = git(repo, "rev-parse", "stash@{0}").stdout.strip()

        def hashes(ahead_seconds: float, cwd: Path) -> dict:
            class ShiftedDatetime(hygiene_core.datetime):
                @classmethod
                def now(cls, tz=None):
                    return super().now(tz) + timedelta(seconds=ahead_seconds)

            real_time = time.time
            with patch.object(hygiene_core.time, "time", side_effect=lambda: real_time() + ahead_seconds), patch.object(
                hygiene_core, "datetime", ShiftedDatetime
            ), patch.object(hygiene_core.Path, "cwd", return_value=cwd):
                plan = hygiene_core.build_plan(repo, repo, load_config(repo))["plan"]
            return {c["id"]: (c["kind"], c["evidence_hash"], c["allowed_actions"]) for c in plan["candidates"]}

        before = hashes(0, repo)
        self.assertEqual({kind for kind, _, _ in before.values()}, set(IMPLEMENTED_CANDIDATE_KINDS))
        (repo / "README.md").write_text("stashed again\n", encoding="utf-8")
        git(repo, "stash", "push", "-m", "second", "--", "README.md")
        self.assertEqual(git(repo, "rev-parse", "stash@{1}").stdout.strip(), stash_sha)
        after = hashes(40 * 86400, self.tempdir)
        moved = sorted(kind for key, (kind, _, _) in before.items() if after.get(key) != before[key])
        self.assertEqual(moved, [], "these kinds hash something that is not a fact about the candidate")

        # The cwd still counts where it is a fact about the candidate: at or below the worktree, removal is off the list.
        worktree_id = next(key for key, (kind, _, _) in before.items() if kind == "worktree")
        self.assertIn("worktree_remove", before[worktree_id][2])
        (linked / "deep").mkdir()
        for inside in (linked, linked / "deep"):
            with self.subTest(cwd=inside.name):
                held = hashes(0, inside)[worktree_id]
                self.assertNotEqual(held[1], before[worktree_id][1])
                self.assertNotIn("worktree_remove", held[2])

    def test_apply_mutex_blocks_concurrent_mutation(self) -> None:
        repo = self.init_repo()
        lock = repo / ".claude-state" / "repo-hygiene" / "apply.lock"
        lock.parent.mkdir(parents=True)
        lock.write_text("busy", encoding="utf-8")
        with self.assertRaises(HygieneError):
            run_apply(repo, candidate_id="generated-report:none", action_id="repo_hygiene_prune_old_runs")

    def test_branch_delete_archives_before_deleting(self) -> None:
        repo = self.init_repo()
        git(repo, "checkout", "-b", "topic")
        (repo / "topic.txt").write_text("topic\n", encoding="utf-8")
        git(repo, "add", "topic.txt")
        git(repo, "commit", "-m", "topic")
        git(repo, "checkout", "master")
        git(repo, "merge", "--no-ff", "topic", "-m", "merge topic")
        scan = run_scan(repo, trust_local_base=True)
        candidate = next(c for c in scan["plan"]["candidates"] if c["kind"] == "branch" and c["evidence"]["branch"]["name"] == "topic")
        result = run_apply(
            repo,
            candidate_id=candidate["id"],
            action_id="branch_archive_delete",
            expected_evidence_hash=candidate["evidence_hash"],
            manual_override=True,
            trust_local_base=True,
        )
        self.assertEqual(result["result"]["status"], "applied")
        self.assertTrue(result["result"]["commands_invoked"])
        self.assertNotEqual(git(repo, "rev-parse", "--verify", "topic", check=False).returncode, 0)
        archive_ref = result["result"]["outcomes"][0]["archive_ref"]
        self.assertEqual(git(repo, "rev-parse", "--verify", archive_ref).returncode, 0)

    def test_stash_promote_creates_recovery_branch_without_drop(self) -> None:
        repo = self.init_repo()
        (repo / "code.py").write_text("print('stash')\n", encoding="utf-8")
        git(repo, "add", "code.py")
        git(repo, "stash", "push", "-m", "codex-temp code")
        scan = run_scan(repo, trust_local_base=True)
        candidate = next(c for c in scan["plan"]["candidates"] if c["kind"] == "stash")
        result = run_apply(
            repo,
            candidate_id=candidate["id"],
            action_id="stash_promote",
            expected_evidence_hash=candidate["evidence_hash"],
            manual_override=True,
            trust_local_base=True,
        )
        self.assertEqual(result["result"]["status"], "applied")
        self.assertIn("hygiene/stash/", result["result"]["outcomes"][0]["branch"])
        self.assertIn("stash@{0}", git(repo, "stash", "list").stdout)

    def test_stash_promote_after_renumber_verifies_existing_recovery_destinations(self) -> None:
        repo = self.init_repo()
        (repo / "code.py").write_text("print('stash A')\n", encoding="utf-8")
        git(repo, "add", "code.py")
        git(repo, "stash", "push", "-m", "codex-temp stash A")
        stash_a = git(repo, "rev-parse", "stash@{0}").stdout.strip()
        scan = run_scan(repo, trust_local_base=True)
        candidate = next(c for c in scan["plan"]["candidates"] if c["kind"] == "stash")
        self.assertEqual(candidate["evidence"]["stash"]["sha"], stash_a)

        (repo / "code.py").write_text("print('stash B')\n", encoding="utf-8")
        git(repo, "add", "code.py")
        git(repo, "stash", "push", "-m", "codex-temp stash B")
        stash_b = git(repo, "rev-parse", "stash@{0}").stdout.strip()
        self.assertNotEqual(stash_a, stash_b)
        self.assertEqual(git(repo, "rev-parse", "stash@{1}").stdout.strip(), stash_a)

        branch = f"hygiene/stash/{stash_a[:12]}"
        ref = f"refs/heads/{branch}"
        wt_path = repo / ".claude-state" / "repo-hygiene" / "stash-worktrees" / stash_a[:12]

        def apply_promote() -> dict:
            return run_apply(
                repo,
                candidate_id=candidate["id"],
                action_id="stash_promote",
                expected_evidence_hash=candidate["evidence_hash"],
                manual_override=True,
                trust_local_base=True,
            )

        def reset_destination() -> None:
            if wt_path.exists():
                git(repo, "worktree", "remove", "--force", str(wt_path), check=False)
                if wt_path.exists():
                    shutil.rmtree(wt_path)
            git(repo, "worktree", "prune", check=False)
            if git(repo, "rev-parse", "--verify", ref, check=False).returncode == 0:
                git(repo, "update-ref", "-d", ref)

        with self.subTest(case="existing_branch_points_to_b_dir_absent"):
            reset_destination()
            try:
                git(repo, "update-ref", ref, stash_b)
                self.assertFalse(wt_path.exists())
                with self.assertRaisesRegex(HygieneError, f"existing recovery branch {branch} points to {stash_b}"):
                    apply_promote()
                self.assertFalse(wt_path.exists())
                self.assertEqual(git(repo, "rev-parse", ref).stdout.strip(), stash_b)
            finally:
                reset_destination()

        with self.subTest(case="existing_dir_points_to_b_branch_absent"):
            reset_destination()
            try:
                wt_path.parent.mkdir(parents=True, exist_ok=True)
                git(repo, "worktree", "add", "--detach", str(wt_path), stash_b)
                with self.assertRaisesRegex(HygieneError, f"points to {stash_b}"):
                    apply_promote()
                self.assertNotEqual(git(repo, "rev-parse", "--verify", ref, check=False).returncode, 0)
                self.assertEqual(git(wt_path, "rev-parse", "HEAD").stdout.strip(), stash_b)
            finally:
                reset_destination()

        with self.subTest(case="existing_dir_plain_directory_inside_repo"):
            reset_destination()
            try:
                wt_path.mkdir(parents=True, exist_ok=True)
                with self.assertRaisesRegex(HygieneError, "inside another git worktree"):
                    apply_promote()
                self.assertNotEqual(git(repo, "rev-parse", "--verify", ref, check=False).returncode, 0)
            finally:
                reset_destination()

        with self.subTest(case="existing_dir_detached_at_a"):
            reset_destination()
            try:
                wt_path.parent.mkdir(parents=True, exist_ok=True)
                git(repo, "worktree", "add", "--detach", str(wt_path), stash_a)
                with self.assertRaisesRegex(HygieneError, "detached HEAD"):
                    apply_promote()
                self.assertNotEqual(git(repo, "rev-parse", "--verify", ref, check=False).returncode, 0)
            finally:
                reset_destination()

        with self.subTest(case="existing_dir_points_to_b_branch_points_to_a"):
            reset_destination()
            try:
                git(repo, "update-ref", ref, stash_a)
                wt_path.parent.mkdir(parents=True, exist_ok=True)
                git(repo, "worktree", "add", "--detach", str(wt_path), stash_b)
                with self.assertRaisesRegex(HygieneError, f"points to {stash_b}"):
                    apply_promote()
                self.assertEqual(git(repo, "rev-parse", ref).stdout.strip(), stash_a)
                self.assertEqual(git(wt_path, "rev-parse", "HEAD").stdout.strip(), stash_b)
            finally:
                reset_destination()

        with self.subTest(case="matching_a_creates_then_reuses_without_drop"):
            reset_destination()
            try:
                first = apply_promote()
                self.assertEqual(first["result"]["status"], "applied")
                self.assertEqual(git(repo, "rev-parse", ref).stdout.strip(), stash_a)
                self.assertEqual(git(wt_path, "rev-parse", "HEAD").stdout.strip(), stash_a)
                self.assertEqual(git(wt_path, "symbolic-ref", "--quiet", "HEAD").stdout.strip(), ref)
                second = apply_promote()
                self.assertEqual(second["result"]["status"], "no_change")
                self.assertEqual(git(repo, "rev-parse", ref).stdout.strip(), stash_a)
                self.assertEqual(git(wt_path, "rev-parse", "HEAD").stdout.strip(), stash_a)
                self.assertEqual(git(wt_path, "symbolic-ref", "--quiet", "HEAD").stdout.strip(), ref)
                self.assertEqual(git(repo, "rev-parse", "stash@{1}").stdout.strip(), stash_a)
            finally:
                reset_destination()

    def renumbered_stash_fixture(self) -> dict:
        """A real repository whose scanned stash A has moved to stash@{1} under a newer stash B."""
        repo = self.init_repo()
        (repo / "code.py").write_text("print('stash A')\n", encoding="utf-8")
        git(repo, "add", "code.py")
        git(repo, "stash", "push", "-m", "codex-temp stash A")
        stash_a = git(repo, "rev-parse", "stash@{0}").stdout.strip()
        scan = run_scan(repo, trust_local_base=True)
        candidate = next(c for c in scan["plan"]["candidates"] if c["kind"] == "stash")
        (repo / "code.py").write_text("print('stash B')\n", encoding="utf-8")
        git(repo, "add", "code.py")
        git(repo, "stash", "push", "-m", "codex-temp stash B")
        stash_b = git(repo, "rev-parse", "stash@{0}").stdout.strip()
        self.assertEqual(git(repo, "rev-parse", "stash@{1}").stdout.strip(), stash_a)
        branch = f"hygiene/stash/{stash_a[:12]}"
        return {
            "repo": repo,
            "a": stash_a,
            "b": stash_b,
            "branch": branch,
            "ref": f"refs/heads/{branch}",
            "wt": repo / ".claude-state" / "repo-hygiene" / "stash-worktrees" / stash_a[:12],
            "apply": lambda: run_apply(
                repo,
                candidate_id=candidate["id"],
                action_id="stash_promote",
                expected_evidence_hash=candidate["evidence_hash"],
                manual_override=True,
                trust_local_base=True,
            ),
        }

    def recovery_destination_state(self, fx: dict) -> tuple:
        """Branch tip, recovery directory content and stash list: what a refusal must leave alone."""
        tip = git(fx["repo"], "rev-parse", "--verify", "--quiet", fx["ref"], check=False).stdout.strip()
        content = None
        if fx["wt"].exists():
            content = sorted(
                (path.relative_to(fx["wt"]).as_posix(), path.read_bytes() if path.is_file() else None)
                for path in fx["wt"].rglob("*")
            )
        return tip, content, git(fx["repo"], "stash", "list", "--format=%H %gs").stdout

    def test_stash_promote_refusals_leave_branch_directory_and_stashes_unchanged(self) -> None:
        def branch_at_b_no_directory(fx: dict) -> str:
            git(fx["repo"], "update-ref", fx["ref"], fx["b"])
            return f"existing recovery branch {fx['branch']} points to {fx['b']}, expected stash {fx['a']}"

        def branch_right_directory_at_b(fx: dict) -> str:
            git(fx["repo"], "update-ref", fx["ref"], fx["a"])
            git(fx["repo"], "worktree", "add", "--detach", str(fx["wt"]), fx["b"])
            return f"points to {fx['b']}, expected stash {fx['a']}"

        def plain_folder(fx: dict) -> str:
            fx["wt"].mkdir(parents=True)
            (fx["wt"] / "keep.txt").write_text("keep\n", encoding="utf-8")
            return "inside another git worktree"

        def worktree_of_another_repository(fx: dict) -> str:
            # Named by the repository, not the stash: fixtures built in the same second share a stash sha.
            other = self.tempdir / f"foreign-{fx['repo'].name}"
            git(self.tempdir, "clone", str(fx["repo"]), str(other))
            git(fx["repo"], "update-ref", "refs/tmp/a", fx["a"])
            git(other, "fetch", str(fx["repo"]), f"refs/tmp/a:{fx['ref']}")
            git(fx["repo"], "update-ref", "-d", "refs/tmp/a")
            git(other, "worktree", "add", str(fx["wt"]), fx["branch"])
            return "does not belong to this repository"

        def unregistered_copy_of_a_registered_worktree(fx: dict) -> str:
            elsewhere = self.tempdir / f"elsewhere-{fx['repo'].name}"
            git(fx["repo"], "update-ref", fx["ref"], fx["a"])
            git(fx["repo"], "worktree", "add", str(elsewhere), fx["branch"])
            shutil.copytree(elsewhere, fx["wt"])
            return "is not a registered worktree of this repository"

        for build in (
            branch_at_b_no_directory,
            branch_right_directory_at_b,
            plain_folder,
            worktree_of_another_repository,
            unregistered_copy_of_a_registered_worktree,
        ):
            with self.subTest(case=build.__name__):
                fx = self.renumbered_stash_fixture()
                message = build(fx)
                before = self.recovery_destination_state(fx)
                with self.assertRaisesRegex(HygieneError, re.escape(message)):
                    fx["apply"]()
                self.assertEqual(self.recovery_destination_state(fx), before)

    def test_stash_promote_refuses_what_changes_or_fails_during_apply(self) -> None:
        real_run_git = hygiene_core.run_git

        def branch_appears_before_create(fx: dict, root: Path, args: list) -> object:
            result = real_run_git(root, args)
            if args[:2] == ["rev-parse", "--verify"] and args[2].startswith(fx["ref"]):
                git(fx["repo"], "update-ref", fx["ref"], fx["b"])
            return result

        def branch_moves_before_worktree_add(fx: dict, root: Path, args: list) -> object:
            if args[:2] == ["worktree", "add"]:
                git(fx["repo"], "update-ref", fx["ref"], fx["b"])
            return real_run_git(root, args)

        def worktree_list_fails(fx: dict, root: Path, args: list) -> object:
            if args[:2] == ["worktree", "list"] and "--porcelain" in args and fx["wt"].exists():
                return hygiene_core.CommandResult(["git", *args], 1, "", "simulated list failure")
            return real_run_git(root, args)

        for wrapper, message, tip in (
            (branch_appears_before_create, "reference already exists", "b"),
            (branch_moves_before_worktree_add, "points to {b}, expected stash {a}", "b"),
            (worktree_list_fails, "git worktree list could not be read: simulated list failure", "a"),
        ):
            with self.subTest(case=wrapper.__name__):
                fx = self.renumbered_stash_fixture()
                stashes = self.recovery_destination_state(fx)[2]

                def wrapped(root: Path, args: list, check: bool = False) -> object:
                    return wrapper(fx, root, list(args))

                with patch.object(hygiene_core, "run_git", wrapped):
                    with self.assertRaisesRegex(HygieneError, message.format(a=fx["a"], b=fx["b"])):
                        fx["apply"]()
                after = self.recovery_destination_state(fx)
                self.assertEqual(after[0], fx[tip])
                self.assertEqual(after[2], stashes)

    def test_stash_promote_refuses_a_stale_read_or_a_borrowed_registration(self) -> None:
        real_run_git = hygiene_core.run_git

        def copy_over_stale_entry(fx: dict, stale_branch: str, stale_sha: str) -> None:
            """A stale admin entry still names the recovery path; the directory there is a copy of another worktree."""
            git(fx["repo"], "update-ref", fx["ref"], fx["a"])
            if stale_branch != fx["branch"]:
                git(fx["repo"], "update-ref", f"refs/heads/{stale_branch}", stale_sha)
            git(fx["repo"], "worktree", "add", "--force", str(fx["wt"]), stale_branch)
            shutil.rmtree(fx["wt"])
            elsewhere = self.tempdir / f"elsewhere-{fx['repo'].name}"
            git(fx["repo"], "worktree", "add", "--force", str(elsewhere), fx["branch"])
            shutil.copytree(elsewhere, fx["wt"])

        for case in ("stale_entry_on_another_branch", "stale_entry_on_the_recovery_branch"):
            with self.subTest(case=case):
                fx = self.renumbered_stash_fixture()
                if case == "stale_entry_on_another_branch":
                    copy_over_stale_entry(fx, "other", fx["b"])
                else:
                    copy_over_stale_entry(fx, fx["branch"], fx["a"])
                before = self.recovery_destination_state(fx)
                with self.assertRaisesRegex(HygieneError, "is not a registered worktree of this repository"):
                    fx["apply"]()
                self.assertEqual(self.recovery_destination_state(fx), before)

        for case in ("advances_during_reuse", "advances_during_create"):
            with self.subTest(case=case):
                fx = self.renumbered_stash_fixture()
                if case == "advances_during_reuse":
                    fx["apply"]()

                def advance_after_head_read(root: Path, args: list, check: bool = False) -> object:
                    result = real_run_git(root, args)
                    if list(args) == ["rev-parse", "--verify", "HEAD^{commit}"] and root.resolve() == fx["wt"].resolve():
                        git(fx["repo"], "update-ref", fx["ref"], fx["b"])
                    return result

                with patch.object(hygiene_core, "run_git", advance_after_head_read):
                    with self.assertRaisesRegex(HygieneError, f"is registered at {fx['b']}"):
                        fx["apply"]()

    def test_stash_promote_failure_after_a_mutation_names_what_was_left(self) -> None:
        real_run_git = hygiene_core.run_git

        def failed_list_with_plausible_output(fx: dict, root: Path, args: list) -> object:
            result = real_run_git(root, args)
            if args == ["worktree", "list", "--porcelain"] and fx["wt"].exists():
                return hygiene_core.CommandResult(result.args, 1, result.stdout, "simulated list failure")
            return result

        def failed_worktree_add(fx: dict, root: Path, args: list) -> object:
            if args[:2] == ["worktree", "add"]:
                return hygiene_core.CommandResult(["git", *args], 1, "", "simulated add failure")
            return real_run_git(root, args)

        for wrapper, cause, left_worktree in (
            (failed_list_with_plausible_output, "worktree list could not be read", True),
            (failed_worktree_add, "simulated add failure", False),
        ):
            with self.subTest(case=wrapper.__name__):
                fx = self.renumbered_stash_fixture()

                def wrapped(root: Path, args: list, check: bool = False) -> object:
                    return wrapper(fx, root, list(args))

                with patch.object(hygiene_core, "run_git", wrapped):
                    with self.assertRaises(HygieneError) as raised:
                        fx["apply"]()
                message = str(raised.exception)
                self.assertIn(cause, message)
                self.assertIn(f"this apply created and did not remove: branch {fx['branch']}", message)
                self.assertEqual(f"worktree {fx['wt'].resolve()}" in message, left_worktree)
                self.assertEqual(fx["wt"].exists(), left_worktree)

        with self.subTest(case="scan_refuses_an_unreadable_worktree_list"):
            repo = self.init_repo()

            def list_fails(root: Path, args: list, check: bool = False) -> object:
                if list(args) == ["worktree", "list", "--porcelain"]:
                    return hygiene_core.CommandResult(["git", *args], 1, "", "simulated list failure")
                return real_run_git(root, args, check)

            with patch.object(hygiene_core, "run_git", list_fails):
                with self.assertRaisesRegex(HygieneError, "worktree list could not be read"):
                    run_scan(repo, trust_local_base=True)

    def test_stash_promote_refuses_prunable_symbolic_and_half_added_destinations(self) -> None:
        real_run_git = hygiene_core.run_git

        with self.subTest(case="registration_turns_prunable_before_the_last_read"):
            fx = self.renumbered_stash_fixture()
            fx["apply"]()

            def remove_dot_git_before_list(root: Path, args: list, check: bool = False) -> object:
                if list(args) == ["worktree", "list", "--porcelain"] and (fx["wt"] / ".git").exists():
                    if root.resolve() == fx["repo"].resolve() and remove_dot_git_before_list.armed:
                        (fx["wt"] / ".git").unlink()
                return real_run_git(root, args)

            remove_dot_git_before_list.armed = False

            def arm_after_git_dir(root: Path, args: list, check: bool = False) -> object:
                if list(args) == ["rev-parse", "--git-dir"]:
                    remove_dot_git_before_list.armed = True
                return remove_dot_git_before_list(root, args)

            with patch.object(hygiene_core, "run_git", arm_after_git_dir):
                with self.assertRaisesRegex(HygieneError, "is not a registered worktree of this repository"):
                    fx["apply"]()

        with self.subTest(case="recovery_ref_is_a_dangling_symbolic_ref"):
            fx = self.renumbered_stash_fixture()
            git(fx["repo"], "symbolic-ref", fx["ref"], "refs/heads/topic")
            with self.assertRaisesRegex(HygieneError, "is a symbolic ref or could not be read"):
                fx["apply"]()
            self.assertNotEqual(git(fx["repo"], "rev-parse", "--verify", "refs/heads/topic", check=False).returncode, 0)
            self.assertEqual(git(fx["repo"], "symbolic-ref", fx["ref"]).stdout.strip(), "refs/heads/topic")
            self.assertFalse(fx["wt"].exists())

        with self.subTest(case="worktree_add_fails_after_populating_the_directory"):
            fx = self.renumbered_stash_fixture()
            git(fx["repo"], "update-ref", fx["ref"], fx["a"])

            def add_then_fail(root: Path, args: list, check: bool = False) -> object:
                result = real_run_git(root, args)
                if list(args[:2]) == ["worktree", "add"]:
                    return hygiene_core.CommandResult(result.args, 1, result.stdout, "post-checkout hook failed")
                return result

            with patch.object(hygiene_core, "run_git", add_then_fail):
                with self.assertRaises(HygieneError) as raised:
                    fx["apply"]()
            # A failed add does not prove who made the directory, so it is named as left in place, not as created.
            self.assertIn(f"not proven to be from this apply: worktree {fx['wt'].resolve()}", str(raised.exception))
            self.assertNotIn("this apply created", str(raised.exception))

        with self.subTest(case="unicode_line_separator_inside_a_worktree_path"):
            listing = "worktree C:/x/reports\u2028daily\nHEAD " + "a" * 40 + "\nbranch refs/heads/b\n\n"
            answer = hygiene_core.CommandResult(["git"], 0, listing, "")
            with patch.object(hygiene_core, "run_git", lambda root, args, check=False: answer):
                parsed = hygiene_core.parse_worktrees(self.tempdir)
            self.assertEqual(parsed[0]["path"], str(Path("C:/x/reports\u2028daily").resolve()))

    def test_stash_promote_refuses_a_symbolic_recovery_ref_before_creating_anything(self) -> None:
        fx = self.renumbered_stash_fixture()
        git(fx["repo"], "update-ref", "refs/heads/topic", fx["a"])
        git(fx["repo"], "symbolic-ref", fx["ref"], "refs/heads/topic")
        registered = git(fx["repo"], "worktree", "list", "--porcelain").stdout
        with self.assertRaisesRegex(HygieneError, "is a symbolic ref or could not be read"):
            fx["apply"]()
        self.assertFalse(fx["wt"].exists())
        self.assertEqual(git(fx["repo"], "worktree", "list", "--porcelain").stdout, registered)
        self.assertEqual(git(fx["repo"], "symbolic-ref", fx["ref"]).stdout.strip(), "refs/heads/topic")

    def test_stash_promote_reads_the_checkout_pointer_after_the_worktree_list(self) -> None:
        real_run_git = hygiene_core.run_git

        def removed(fx: dict) -> None:
            (fx["wt"] / ".git").unlink()

        def replace_pointer(fx: dict, content: bytes) -> None:
            # Git marks the pointer hidden, and Windows refuses to truncate a hidden file.
            removed(fx)
            (fx["wt"] / ".git").write_bytes(content)

        def names_a_missing_place(fx: dict) -> None:
            replace_pointer(fx, b"gitdir: C:/fixture/missing\n")

        def names_another_admin_entry(fx: dict) -> None:
            other = self.tempdir / f"other-{fx['repo'].name}"
            git(fx["repo"], "worktree", "add", "--detach", str(other), fx["a"])
            replace_pointer(fx, (other / ".git").read_bytes())

        for locked in (True, False):
            for damage in (removed, names_a_missing_place, names_another_admin_entry):
                for moment in ("before_the_list", "after_the_list"):
                    with self.subTest(locked=locked, damage=damage.__name__, moment=moment):
                        fx = self.renumbered_stash_fixture()
                        fx["apply"]()
                        if locked:
                            git(fx["repo"], "worktree", "lock", "--reason", "portable", str(fx["wt"]))
                        state = {"armed": False, "done": False}

                        def wrapped(root: Path, args: list, check: bool = False) -> object:
                            if list(args) == ["rev-parse", "--git-dir"]:
                                state["armed"] = True
                            last_list = state["armed"] and not state["done"]
                            last_list = last_list and list(args) == ["worktree", "list", "--porcelain"]
                            if last_list:
                                state["done"] = True
                                if moment == "before_the_list":
                                    damage(fx)
                            result = real_run_git(root, args, check)
                            if last_list and moment == "after_the_list":
                                damage(fx)
                            return result

                        with patch.object(hygiene_core, "run_git", wrapped):
                            with self.assertRaisesRegex(HygieneError, "is not a registered worktree of this repository"):
                                fx["apply"]()
                        self.assertTrue(state["done"], "the fixture damaged the checkout during the apply")

    def test_stash_promote_after_a_failed_add_does_not_claim_a_directory_it_cannot_prove(self) -> None:
        real_run_git = hygiene_core.run_git
        for branch_exists in (True, False):
            with self.subTest(branch_exists=branch_exists):
                fx = self.renumbered_stash_fixture()
                if branch_exists:
                    git(fx["repo"], "update-ref", fx["ref"], fx["a"])

                def other_process_takes_the_directory(root: Path, args: list, check: bool = False) -> object:
                    if list(args[:2]) == ["worktree", "add"]:
                        fx["wt"].mkdir(parents=True)
                        (fx["wt"] / "keep.txt").write_text("mine\n", encoding="utf-8")
                    return real_run_git(root, args, check)

                with patch.object(hygiene_core, "run_git", other_process_takes_the_directory):
                    with self.assertRaises(HygieneError) as raised:
                        fx["apply"]()
                message = str(raised.exception)
                self.assertIn(f"not proven to be from this apply: worktree {fx['wt'].resolve()}", message)
                claim = f"this apply created and did not remove: branch {fx['branch']}"
                self.assertEqual(claim in message, not branch_exists)
                self.assertEqual("this apply created" in message, not branch_exists)
                self.assertNotIn("this apply created and did not remove: worktree", message)
                self.assertEqual((fx["wt"] / "keep.txt").read_text(encoding="utf-8"), "mine\n")

    def make_case_sensitive(self, directory: Path) -> None:
        """Make names that differ only by case distinct inside this empty directory, or skip where the host cannot."""
        if os.name != "nt":
            return
        done = subprocess.run(
            ["fsutil", "file", "setCaseSensitiveInfo", str(directory), "enable"], capture_output=True, text=True
        )
        # fsutil can report a failure and still exit 0, so the directory itself is asked.
        probe = directory / "Case-Probe"
        probe.mkdir()
        sensitive = not (directory / "case-probe").exists()
        probe.rmdir()
        if not sensitive:
            self.skipTest(f"case-sensitive directories are not available: {done.stdout.strip() or done.stderr.strip()}")

    def test_stash_promote_refuses_a_copy_whose_path_differs_only_by_case(self) -> None:
        for link_dot_git in (False, True):
            with self.subTest(link_dot_git=link_dot_git):
                fx = self.renumbered_stash_fixture()
                state_dir = fx["wt"].parent.parent
                # Only an empty directory can be made case-sensitive, so the scanned state is moved out and back.
                aside = state_dir.with_name("state-aside")
                state_dir.rename(aside)
                state_dir.mkdir()
                self.make_case_sensitive(state_dir)
                for child in list(aside.iterdir()):
                    child.rename(state_dir / child.name)
                aside.rmdir()
                real = state_dir / "Stash-Worktrees" / fx["wt"].name
                real.parent.mkdir()
                git(fx["repo"], "update-ref", fx["ref"], fx["a"])
                git(fx["repo"], "worktree", "add", str(real), fx["branch"])
                shutil.copytree(real, fx["wt"])
                if link_dot_git:
                    # One .git file in two directories: the pointers agree, so only the listed directory tells them apart.
                    (fx["wt"] / ".git").unlink()
                    os.link(real / ".git", fx["wt"] / ".git")
                self.assertFalse(os.path.samefile(real, fx["wt"]), "the fixture made two directories")
                before = self.recovery_destination_state(fx)
                with self.assertRaisesRegex(HygieneError, "is not a registered worktree of this repository"):
                    fx["apply"]()
                self.assertEqual(self.recovery_destination_state(fx), before)

    def test_same_file_matches_names_exactly_where_only_case_differs(self) -> None:
        holder = self.tempdir / "case-names"
        holder.mkdir()
        self.make_case_sensitive(holder)
        # Every spelling of "abc": 8 distinct directories. The oracle is plain string equality of the names.
        names = ["".join(c.upper() if mask >> i & 1 else c for i, c in enumerate("abc")) for mask in range(8)]
        for name in names:
            (holder / name).mkdir()
        for left in names:
            for right in names:
                self.assertEqual(hygiene_core.same_file(holder / left, holder / right), left == right, (left, right))
            self.assertFalse(hygiene_core.same_file(holder / left, holder / "missing"), left)

    def test_stash_promote_last_read_is_one_look_inside_the_checkout(self) -> None:
        real_run_git = hygiene_core.run_git

        def branch_moves(fx: dict) -> None:
            git(fx["repo"], "update-ref", fx["ref"], fx["b"])

        def checkout_switches(fx: dict) -> None:
            git(fx["wt"], "checkout", "--detach", fx["b"])

        def pointer_gains_a_leading_space(fx: dict) -> None:
            content = (fx["wt"] / ".git").read_bytes()
            (fx["wt"] / ".git").unlink()
            (fx["wt"] / ".git").write_bytes(b" " + content)

        for locked in (True, False):
            for change in (branch_moves, checkout_switches, pointer_gains_a_leading_space):
                for created in (True, False):
                    with self.subTest(locked=locked, change=change.__name__, created=created):
                        if created and locked:
                            continue  # a new checkout cannot have been locked beforehand
                        fx = self.renumbered_stash_fixture()
                        if not created:
                            fx["apply"]()
                            if locked:
                                git(fx["repo"], "worktree", "lock", "--reason", "portable", str(fx["wt"]))
                        state = {"armed": False, "done": False}

                        def wrapped(root: Path, args: list, check: bool = False) -> object:
                            if list(args) == ["rev-parse", "--git-dir"]:
                                state["armed"] = True
                            result = real_run_git(root, args, check)
                            if state["armed"] and not state["done"] and list(args[:2]) == ["worktree", "list"]:
                                state["done"] = True
                                change(fx)
                            return result

                        with patch.object(hygiene_core, "run_git", wrapped):
                            with self.assertRaises(HygieneError):
                                fx["apply"]()
                        self.assertTrue(state["done"], "the fixture changed the checkout after the list was read")

    def test_same_file_matches_nothing_for_a_path_the_system_cannot_take(self) -> None:
        self.assertFalse(hygiene_core.same_file(self.tempdir / "nul\x00name", self.tempdir))

    def test_stash_promote_failure_does_not_say_where_a_created_worktree_is_now(self) -> None:
        real_run_git = hygiene_core.run_git
        fx = self.renumbered_stash_fixture()

        def moved_away_and_replaced(root: Path, args: list, check: bool = False) -> object:
            result = real_run_git(root, args, check)
            if list(args[:2]) == ["worktree", "add"]:
                git(fx["repo"], "worktree", "move", "--force", "--force", str(fx["wt"]), str(fx["wt"].with_name("moved")))
                fx["wt"].mkdir()
                (fx["wt"] / "keep.txt").write_text("mine\n", encoding="utf-8")
            return result

        with patch.object(hygiene_core, "run_git", moved_away_and_replaced):
            with self.assertRaises(HygieneError) as raised:
                fx["apply"]()
        message = str(raised.exception)
        claim = f"this apply created and did not remove: branch {fx['branch']}, worktree {fx['wt'].resolve()}"
        self.assertIn(claim, message)
        self.assertNotIn("left in place", message)

    def test_stash_promote_failure_names_a_created_worktree_that_was_moved_away(self) -> None:
        real_run_git = hygiene_core.run_git
        fx = self.renumbered_stash_fixture()

        def moved_away(root: Path, args: list, check: bool = False) -> object:
            result = real_run_git(root, args, check)
            if list(args[:2]) == ["worktree", "add"]:
                git(fx["repo"], "worktree", "move", "--force", "--force", str(fx["wt"]), str(fx["wt"].with_name("moved")))
            return result

        with patch.object(hygiene_core, "run_git", moved_away):
            with self.assertRaises(HygieneError) as raised:
                fx["apply"]()
        claim = f"this apply created and did not remove: branch {fx['branch']}, worktree {fx['wt'].resolve()}"
        self.assertIn(claim, str(raised.exception))

    def test_inventory_digest_records_a_file_link_and_not_what_its_target_does(self) -> None:
        run = self.tempdir / "linked-run"
        run.mkdir()
        targets = [self.tempdir / "target-a.bin", self.tempdir / "target-b.bin"]
        for target in targets:
            target.write_bytes(b"four")
        link = run / "receipt.bin"
        try:
            os.symlink(targets[0], link)
        except OSError as exc:
            self.skipTest(f"file symlinks are not available: {exc}")
        first = hygiene_core.path_inventory(run)
        later = targets[0].stat().st_mtime_ns + 1_000_000_000
        os.utime(targets[0], ns=(later, later))
        self.assertEqual(hygiene_core.path_inventory(run), first)
        link.unlink()
        os.symlink(targets[1], link)
        self.assertNotEqual(hygiene_core.path_inventory(run)["entries_digest"], first["entries_digest"])

    def test_inventory_takes_nothing_from_the_target_of_a_link(self) -> None:
        outside = self.tempdir / "outside"
        outside.mkdir()

        def resize(target: Path) -> None:
            (target / "f.bin" if target.is_dir() else target).write_bytes(b"five!")

        def remove(target: Path) -> None:
            shutil.rmtree(target) if target.is_dir() else target.unlink()

        def change_kind(target: Path) -> None:
            was_dir = target.is_dir()
            remove(target)
            target.write_bytes(b"four") if was_dir else target.mkdir()

        for to_directory in (False, True):
            for change in (resize, remove, change_kind):
                with self.subTest(to_directory=to_directory, change=change.__name__):
                    name = f"{change.__name__}-{int(to_directory)}"
                    run = self.tempdir / f"run-{name}"
                    (run / "sub").mkdir(parents=True)
                    (run / "sub" / "own.bin").write_bytes(b"ab")
                    (run / "zz.bin").write_bytes(b"c")
                    target = outside / name
                    if to_directory:
                        target.mkdir()
                        (target / "f.bin").write_bytes(b"four")
                    else:
                        target.write_bytes(b"four")
                    try:
                        os.symlink(target, run / "a-link", target_is_directory=to_directory)
                    except OSError as exc:
                        self.skipTest(f"symlinks are not available: {exc}")
                    first = hygiene_core.path_inventory(run)
                    change(target)
                    # The apply compares evidence_hash() of the whole evidence, inventory included.
                    later = hygiene_core.path_inventory(run)
                    self.assertEqual(
                        hygiene_core.evidence_hash({"inventory": later}),
                        hygiene_core.evidence_hash({"inventory": first}),
                        (first, later),
                    )
                    self.assertEqual(first["bytes"], 3, "only the run's own two files")
                    self.assertEqual(first["file_count"], 3, "a link is one entry, whatever it names")

    def test_worktree_scan_from_a_directory_differing_only_by_case_is_not_inside_it(self) -> None:
        repo = self.init_repo()
        holder = self.tempdir / "cased"
        holder.mkdir()
        self.make_case_sensitive(holder)
        lane = holder / "lane"
        git(repo, "worktree", "add", "--detach", str(lane), "HEAD")
        (holder / "Lane" / "sub").mkdir(parents=True)
        (lane / ".git-free-subdir").mkdir()

        def scanned_from(cwd: Path) -> bool:
            previous = Path.cwd()
            os.chdir(cwd)
            try:
                plan = run_scan(repo, trust_local_base=True)["plan"]
            finally:
                os.chdir(previous)
            found = [c for c in plan["candidates"] if c["kind"] == "worktree" and c["path"] == str(lane.resolve())]
            return found[0]["evidence"]["cwd_inside_worktree"]

        self.assertFalse(scanned_from(holder / "Lane" / "sub"))
        self.assertTrue(scanned_from(lane / ".git-free-subdir"))
        self.assertTrue(scanned_from(lane))

    def test_stash_promote_never_lets_git_recreate_the_recovery_branch_from_a_remote(self) -> None:
        real_run_git = hygiene_core.run_git

        def delete_the_branch(fx: dict) -> None:
            git(fx["repo"], "update-ref", "-d", fx["ref"])

        def delete_the_checkout_pointer(fx: dict) -> None:
            (fx["wt"] / ".git").unlink()

        for change, moment in (
            (delete_the_branch, "before_the_add"),
            (delete_the_branch, "after_the_add"),
            (delete_the_checkout_pointer, "after_the_add"),
        ):
            with self.subTest(change=change.__name__, moment=moment):
                fx = self.renumbered_stash_fixture()
                git(fx["repo"], "update-ref", fx["ref"], fx["a"])
                git(fx["repo"], "remote", "add", "origin", "https://example.invalid/origin.git")
                git(fx["repo"], "update-ref", f"refs/remotes/origin/{fx['branch']}", fx["a"])
                head = git(fx["repo"], "symbolic-ref", "HEAD").stdout

                def wrapped(root: Path, args: list, check: bool = False) -> object:
                    adding = list(args[:2]) == ["worktree", "add"]
                    if adding and moment == "before_the_add":
                        change(fx)
                    result = real_run_git(root, args, check)
                    if adding and moment == "after_the_add":
                        change(fx)
                    return result

                with patch.object(hygiene_core, "run_git", wrapped):
                    with self.assertRaises(HygieneError) as raised:
                        fx["apply"]()
                message = str(raised.exception)
                self.assertNotIn("created and did not remove: branch", message)
                if change is delete_the_branch:
                    gone = git(fx["repo"], "rev-parse", "--verify", fx["ref"], check=False).returncode != 0
                    self.assertTrue(gone, "git made the branch again")
                    if moment == "before_the_add":
                        # Current git says the name matched several remotes; older git says it is no reference.
                        self.assertRegex(message, "matched multiple|invalid reference")
                # A checkout that lost its pointer sits inside the repository: nothing may act on the repository.
                self.assertEqual(git(fx["repo"], "symbolic-ref", "HEAD").stdout, head)

    def test_stash_promote_cannot_be_given_a_default_remote_that_recreates_the_recovery_branch(self) -> None:
        real_run_git = hygiene_core.run_git
        # The repository's own remotes and settings must not be able to decide the guess, whatever they are called.
        names = ("origin", "hygiene-no-such-remote", "hygiene-no-guess-a", "hygiene-no-guess-b")
        for name, configured_default in [(name, None) for name in names] + [(name, name) for name in names]:
            with self.subTest(remote=name, configured_default=configured_default):
                fx = self.renumbered_stash_fixture()
                git(fx["repo"], "update-ref", fx["ref"], fx["a"])
                git(fx["repo"], "remote", "add", name, "https://example.invalid/remote.git")
                git(fx["repo"], "update-ref", f"refs/remotes/{name}/{fx['branch']}", fx["a"])
                if configured_default:
                    git(fx["repo"], "config", "checkout.defaultRemote", configured_default)

                def delete_before_the_add(root: Path, args: list, check: bool = False) -> object:
                    if list(args[:2]) == ["worktree", "add"]:
                        git(fx["repo"], "update-ref", "-d", fx["ref"])
                    return real_run_git(root, args, check)

                with patch.object(hygiene_core, "run_git", delete_before_the_add):
                    with self.assertRaises(HygieneError):
                        fx["apply"]()
                gone = git(fx["repo"], "rev-parse", "--verify", fx["ref"], check=False).returncode != 0
                self.assertTrue(gone, "git made the branch again")

    def test_stash_promote_never_checks_out_another_ref_that_shares_the_branch_name(self) -> None:
        real_run_git = hygiene_core.run_git
        # Every place git looks for a short name ahead of, or instead of, the branch; the last is a ref file that no
        # `show-ref` lists, directly under the git directory. Each names B while the recovery branch holds A.
        shadows = ("refs/{}", "refs/tags/{}", "refs/remotes/{}", "refs/remotes/{}/HEAD", None)

        def plant(fx: dict, shadow: object) -> None:
            if shadow:
                git(fx["repo"], "update-ref", shadow.format(fx["branch"]), fx["b"])
                return
            loose = fx["repo"] / ".git" / Path(fx["branch"])
            loose.parent.mkdir(parents=True, exist_ok=True)
            loose.write_text(fx["b"] + "\n", encoding="utf-8", newline="\n")

        for shadow in shadows:
            for gone in (False, True):
                with self.subTest(shadow=shadow, branch_deleted_during_apply=gone):
                    fx = self.renumbered_stash_fixture()

                    def around_the_add(root: Path, args: list, check: bool = False) -> object:
                        adding = list(args[:2]) == ["worktree", "add"]
                        if adding:
                            plant(fx, shadow)  # after every look apply takes before the add
                        result = real_run_git(root, args, check)
                        if adding and gone:
                            git(fx["repo"], "update-ref", "-d", fx["ref"])
                        return result

                    with patch.object(hygiene_core, "run_git", around_the_add):
                        if gone:
                            with self.assertRaises(HygieneError):
                                fx["apply"]()
                        else:
                            fx["apply"]()
                    head = git(fx["wt"], "rev-parse", "HEAD").stdout.strip()
                    self.assertEqual(head, fx["a"], "another ref was checked out")
                    if not gone:
                        self.assertEqual(git(fx["wt"], "symbolic-ref", "HEAD").stdout.strip(), fx["ref"])

    def test_capped_inventory_takes_files_in_the_order_the_filesystem_lists_them(self) -> None:
        # The oracle is the filesystem's own listing. No Python sort key is it: str.upper turns a sharp s into SS.
        for index, names in enumerate((("a.bin", "Z000.bin", "Z001.bin"), ("a.bin", "T.bin", "\u00df.bin"))):
            with self.subTest(names=names):
                run = self.tempdir / f"capped-run-{index}"
                run.mkdir()
                for name in names:
                    (run / name).write_bytes(b"four")
                listed = os.listdir(run)[:2]
                first = hygiene_core.path_inventory(run, max_files=2)
                self.assertEqual(first["sample"], listed)
                (run / listed[1]).write_bytes(b"five!")
                later = hygiene_core.path_inventory(run, max_files=2)
                self.assertEqual((first["bytes"], later["bytes"]), (8, 9))
                self.assertNotEqual(later["entries_digest"], first["entries_digest"])

    def test_generated_report_that_was_not_read_whole_is_never_offered_for_pruning(self) -> None:
        repo = self.init_repo()
        old_run = self.prunable_run(repo)
        real_scandir = os.scandir

        def too_many_files() -> contextlib.AbstractContextManager:
            for number in range(501):
                (old_run / f"f{number:03}.txt").write_text("x", encoding="utf-8")
            return contextlib.nullcontext()

        def unreadable_file() -> contextlib.AbstractContextManager:
            return patch.object(hygiene_core, "file_digest", side_effect=OSError("locked"), create=True)

        def unlistable_directory() -> contextlib.AbstractContextManager:
            def scandir(target: object) -> object:
                if Path(os.fspath(target)).name == "sub":
                    raise PermissionError("denied")
                return real_scandir(target)

            return patch.object(hygiene_core.os, "scandir", scandir)

        for build in (unreadable_file, unlistable_directory, too_many_files):
            with self.subTest(case=build.__name__), build():
                candidate = self.generated_candidate(repo, old_run)
                self.assertNotIn("repo_hygiene_prune_old_runs", candidate["allowed_actions"])
                self.assertEqual(candidate["decision"], "retain")

    def test_config_refuses_a_control_character_in_a_path(self) -> None:
        # Git prints a worktree path raw, so a newline in the state root is refused before anything is created.
        repo = self.init_repo()
        config_path = repo / "tools" / "repo-hygiene" / "hygiene.config.json"
        config = json.loads(config_path.read_text(encoding="utf-8"))
        config["state_root"] = ".claude-state/night\nshift"
        config_path.write_text(json.dumps(config, indent=2), encoding="utf-8")
        with self.assertRaisesRegex(HygieneError, "control characters"):
            load_config(repo)

    def test_stash_promote_git_calls_write_no_inherited_trace(self) -> None:
        fx = self.renumbered_stash_fixture()
        fx["apply"]()
        victim = fx["repo"] / "README.md"
        before = victim.read_bytes()
        names = ("GIT_TRACE", "GIT_TRACE2", "GIT_TRACE2_EVENT", "GIT_TRACE2_PERF", "GIT_TRACE_SETUP")
        with patch.dict(os.environ, {name: str(victim) for name in names}):
            fx["apply"]()
        self.assertEqual(victim.read_bytes(), before)

    def test_stash_promote_refuses_a_checkout_swapped_in_after_the_branch_was_attached(self) -> None:
        real_run_git = hygiene_core.run_git
        fx = self.renumbered_stash_fixture()
        other = self.tempdir / f"other-{fx['repo'].name}"

        def swap_after_attach(root: Path, args: list, check: bool = False) -> object:
            result = real_run_git(root, args, check)
            if "switch" in args:
                git(fx["repo"], "worktree", "move", "--force", "--force", str(fx["wt"]), str(fx["wt"].with_name("moved")))
                git(fx["repo"], "worktree", "add", "--force", str(other), fx["branch"])
                git(fx["repo"], "worktree", "move", str(other), str(fx["wt"]))
            return result

        with patch.object(hygiene_core, "run_git", swap_after_attach):
            with self.assertRaisesRegex(HygieneError, "is not a registered worktree of this repository"):
                fx["apply"]()

    @unittest.skipUnless(os.name == "nt", "junctions are an NTFS feature")
    def test_inventory_sees_a_retargeted_junction_without_walking_into_it(self) -> None:
        import _winapi

        outside = self.tempdir / "junction-targets"
        for name in ("a", "b"):
            (outside / name).mkdir(parents=True)
            (outside / name / "f.bin").write_bytes(b"four")
        run = self.tempdir / "junction-run"
        (run / "sub").mkdir(parents=True)
        (run / "sub" / "own.bin").write_bytes(b"ab")
        link = run / "sub" / "cache"
        _winapi.CreateJunction(str(outside / "a"), str(link))
        first = hygiene_core.path_inventory(run)
        self.assertEqual(hygiene_core.path_inventory(run), first)
        os.rmdir(link)  # removes the junction, not what it names
        _winapi.CreateJunction(str(outside / "b"), str(link))
        later = hygiene_core.path_inventory(run)
        self.assertNotEqual(later["entries_digest"], first["entries_digest"])
        self.assertEqual((later["file_count"], later["bytes"]), (1, 2), "nothing behind the junction is counted")

    def test_stash_promote_leaves_alone_a_worktree_moved_into_the_recovery_path_after_the_add(self) -> None:
        real_run_git = hygiene_core.run_git
        fx = self.renumbered_stash_fixture()
        other = self.tempdir / f"other-{fx['repo'].name}"
        git(fx["repo"], "worktree", "add", "--detach", str(other), fx["b"])

        def another_takes_the_path(root: Path, args: list, check: bool = False) -> object:
            result = real_run_git(root, args, check)
            if list(args[:2]) == ["worktree", "add"]:
                git(fx["repo"], "worktree", "move", "--force", "--force", str(fx["wt"]), str(fx["wt"].with_name("moved")))
                git(fx["repo"], "worktree", "move", str(other), str(fx["wt"]))
            return result

        with patch.object(hygiene_core, "run_git", another_takes_the_path):
            with self.assertRaises(HygieneError):
                fx["apply"]()
        self.assertEqual(git(fx["wt"], "rev-parse", "HEAD").stdout.strip(), fx["b"])
        self.assertNotEqual(git(fx["wt"], "symbolic-ref", "--quiet", "HEAD", check=False).returncode, 0)

    def test_stash_promote_leaves_alone_an_equal_checkout_moved_into_the_recovery_path(self) -> None:
        # The replacement is detached at the same commit as the checkout apply added, so only its identity differs.
        real_run_git = hygiene_core.run_git
        fx = self.renumbered_stash_fixture()
        other = self.tempdir / f"other-{fx['repo'].name}"
        git(fx["repo"], "worktree", "add", "--detach", str(other), fx["a"])
        force = ("--force", "--force")

        def an_equal_checkout_takes_the_path(root: Path, args: list, check: bool = False) -> object:
            result = real_run_git(root, args, check)
            if list(args[:2]) == ["worktree", "add"]:
                git(fx["repo"], "worktree", "move", *force, str(fx["wt"]), str(fx["wt"].with_name("moved")))
                git(fx["repo"], "worktree", "move", str(other), str(fx["wt"]))
            return result

        with patch.object(hygiene_core, "run_git", an_equal_checkout_takes_the_path):
            with self.assertRaises(HygieneError):
                fx["apply"]()
        self.assertNotEqual(git(fx["wt"], "symbolic-ref", "--quiet", "HEAD", check=False).returncode, 0)
        self.assertNotIn("\nlocked", git(fx["repo"], "worktree", "list", "--porcelain").stdout, "apply left its lock")

    def test_stash_promote_leaves_no_lock_behind(self) -> None:
        real_run_git = hygiene_core.run_git
        for fail in (False, True):
            with self.subTest(add_reports_failure=fail):
                fx = self.renumbered_stash_fixture()

                def add_then_fail(root: Path, args: list, check: bool = False) -> object:
                    result = real_run_git(root, args, check)
                    if fail and list(args[:2]) == ["worktree", "add"]:
                        return hygiene_core.CommandResult(result.args, 1, result.stdout, "post-checkout hook failed")
                    return result

                with patch.object(hygiene_core, "run_git", add_then_fail):
                    with self.assertRaises(HygieneError) if fail else contextlib.nullcontext():
                        fx["apply"]()
                self.assertNotIn("\nlocked", git(fx["repo"], "worktree", "list", "--porcelain").stdout)

    def test_stash_promote_refuses_to_reuse_a_recovery_branch_that_a_second_worktree_holds(self) -> None:
        fx = self.renumbered_stash_fixture()
        fx["apply"]()
        second = self.tempdir / f"second-{fx['repo'].name}"
        git(fx["repo"], "worktree", "add", "--force", str(second), fx["branch"])
        with self.assertRaisesRegex(HygieneError, "also checked out"):
            fx["apply"]()

    @unittest.skipUnless(os.name == "nt", "junctions are an NTFS feature")
    def test_generated_report_with_an_unreadable_junction_is_retained(self) -> None:
        import _winapi

        repo = self.init_repo()
        old_run = self.prunable_run(repo)
        target = self.tempdir / "junction-target"
        target.mkdir()
        _winapi.CreateJunction(str(target), str(old_run / "sub" / "cache"))
        with patch.object(hygiene_core.os, "readlink", side_effect=PermissionError("denied")):
            candidate = self.generated_candidate(repo, old_run)
        self.assertEqual(candidate["decision"], "retain")

    def test_inventory_does_not_open_a_special_file(self) -> None:
        import stat as stat_module

        run = self.tempdir / "special-run"
        run.mkdir()
        (run / "pipe").write_bytes(b"four")
        real_lstat = Path.lstat

        def as_fifo(target: Path) -> os.stat_result:
            info = real_lstat(target)
            if target.name != "pipe":
                return info
            return os.stat_result((stat_module.S_IFIFO | 0o600, *tuple(info)[1:]))

        with patch.object(Path, "lstat", as_fifo), patch.object(hygiene_core, "file_digest") as digest:
            inv = hygiene_core.path_inventory(run, contents=True)
        digest.assert_not_called()
        self.assertEqual(inv["unread"], 1)

    @unittest.skipUnless(hasattr(os, "mkfifo"), "FIFOs are a POSIX feature")
    def test_inventory_finishes_on_a_real_fifo(self) -> None:
        run = self.tempdir / "fifo-run"
        run.mkdir()
        os.mkfifo(run / "pipe", 0o600)
        self.assertEqual(hygiene_core.path_inventory(run, contents=True)["unread"], 1)

    def test_inventory_does_not_read_a_file_that_replaced_the_one_it_looked_at(self) -> None:
        real_lstat = Path.lstat
        for kind in ("another_file", "link_out"):
            with self.subTest(kind=kind):
                run = self.tempdir / f"replaced-{kind}"
                run.mkdir()
                (run / "summary.md").write_bytes(b"four")
                outside = self.tempdir / f"outside-{kind}"
                outside.write_bytes(b"else")
                if kind == "link_out":
                    try:
                        os.symlink(outside, self.tempdir / "link-out")
                    except OSError as exc:
                        self.skipTest(f"file symlinks are not available: {exc}")
                replacement = self.tempdir / "link-out" if kind == "link_out" else outside

                def replace_after_the_look(target: Path) -> os.stat_result:
                    info = real_lstat(target)
                    if target.name == "summary.md" and os.path.lexists(replacement):
                        os.replace(replacement, target)
                    return info

                with patch.object(Path, "lstat", replace_after_the_look):
                    inv = hygiene_core.path_inventory(run, contents=True)
                self.assertEqual(inv["unread"], 1)

    def test_inventory_names_are_distinct_for_distinct_paths(self) -> None:
        # Oracle: the path's own parts. On POSIX a backslash is part of a name, not a separator.
        parts = ("a", "b", "a\\b", "a\\", "\\b", " a", "a ")
        paths = [(first,) for first in parts] + [(first, second) for first in parts for second in parts]
        names = {hygiene_core.inventory_name(PurePosixPath(*path)) for path in paths}
        self.assertEqual(len(names), len(paths))

    @unittest.skipIf(os.name == "nt", "a name cannot hold a backslash on NTFS")
    def test_inventory_digest_tells_a_backslash_name_from_a_nested_one(self) -> None:
        run = self.tempdir / "backslash-run"
        (run / "a").mkdir(parents=True)
        (run / "a\\b").write_bytes(b"four")
        first = hygiene_core.path_inventory(run, contents=True)
        os.replace(run / "a\\b", run / "a" / "b")
        self.assertNotEqual(hygiene_core.path_inventory(run, contents=True)["entries_digest"], first["entries_digest"])

    def test_config_refuses_every_kind_of_control_character_in_a_path(self) -> None:
        for code in (*range(32), 127, *range(128, 160)):
            with self.subTest(code=code):
                value = f".claude-state/night{chr(code)}shift"
                problem = hygiene_core.validate_repo_relative_value(value, "state_root")
                self.assertIn("control characters", str(problem))

    def test_inventory_is_truncated_only_when_a_file_is_left_out(self) -> None:
        cap = 3
        for count in range(1, cap + 3):
            for nested in (False, True):
                with self.subTest(count=count, last_file_nested=nested):
                    run = self.tempdir / f"cap-{count}-{int(nested)}"
                    (run / "sub").mkdir(parents=True)
                    for number in range(count):
                        parent = run / "sub" if nested and number == count - 1 else run
                        (parent / f"f{number}.txt").write_bytes(b"x")
                    inv = hygiene_core.path_inventory(run, max_files=cap)
                    self.assertEqual((inv["truncated"], inv["file_count"]), (count > cap, min(count, cap)))

    def test_stash_promote_runs_the_post_checkout_hook_once(self) -> None:
        fx = self.renumbered_stash_fixture()
        hooks = self.tempdir / f"hooks-{fx['repo'].name}"
        hooks.mkdir()
        log = self.tempdir / f"hook-{fx['repo'].name}.log"
        hook = hooks / "post-checkout"
        hook.write_text(f"#!/bin/sh\necho ran >> {shlex.quote(log.as_posix())}\n", encoding="utf-8", newline="\n")
        hook.chmod(0o755)
        git(fx["repo"], "config", "core.hooksPath", hooks.as_posix())
        fx["apply"]()
        self.assertEqual(log.read_text(encoding="utf-8").splitlines(), ["ran"])

    def test_stash_promote_refuses_a_recovery_branch_in_use_elsewhere_and_creates_nothing(self) -> None:
        fx = self.renumbered_stash_fixture()
        git(fx["repo"], "update-ref", fx["ref"], fx["a"])
        git(fx["repo"], "worktree", "add", str(self.tempdir / f"holder-{fx['repo'].name}"), fx["branch"])
        before = self.recovery_destination_state(fx)
        registered = git(fx["repo"], "worktree", "list", "--porcelain").stdout
        with self.assertRaisesRegex(HygieneError, "already"):
            fx["apply"]()
        self.assertEqual(self.recovery_destination_state(fx), before)
        self.assertEqual(git(fx["repo"], "worktree", "list", "--porcelain").stdout, registered)

    def test_stash_promote_reports_created_or_reused_and_never_resets_a_dirty_worktree(self) -> None:
        fx = self.renumbered_stash_fixture()

        def reported(applied: dict) -> tuple:
            outcome = applied["result"]["outcomes"][0]
            return applied["result"]["status"], outcome.get("branch_created"), outcome.get("worktree_created")

        self.assertEqual(reported(fx["apply"]()), ("applied", True, True))
        (fx["wt"] / "code.py").write_text("print('local edit')\n", encoding="utf-8")
        (fx["wt"] / "untracked.txt").write_text("mine\n", encoding="utf-8")
        before = self.recovery_destination_state(fx)
        self.assertEqual(reported(fx["apply"]()), ("no_change", False, False))
        self.assertEqual(self.recovery_destination_state(fx), before)

        git(fx["repo"], "worktree", "remove", "--force", str(fx["wt"]))
        self.assertEqual(reported(fx["apply"]()), ("applied", False, True))
        self.assertEqual(git(fx["wt"], "rev-parse", "HEAD").stdout.strip(), fx["a"])

    def approved_closeout(self, repo: Path) -> tuple[dict, str]:
        (repo / "work.py").write_text("print('work')\n", encoding="utf-8")
        tx = open_transaction(repo)
        packet = json.loads((Path(tx["tx_dir"]) / "decision-packet.json").read_text(encoding="utf-8"))
        unit_id = packet["dirty_commit_units"][0]["id"]
        recommendation = {
            "tx_id": tx["tx_id"],
            "decision_packet_hash": tx["decision_packet_hash"],
            "summary": "Commit the selected commit unit, keep cleanup recommendations symbolic, then publish manually.",
            "actions": [{"action_id": "commit_unit_commit", "commit_unit_id": unit_id}],
            "cleanup_actions": [],
            "residual_risks": [],
        }
        recorded = self.record_recommendation(repo, tx, recommendation)
        for reviewer_id in ["stranger-a", "stranger-b"]:
            self.record_review(
                repo,
                tx,
                {
                    "tx_id": tx["tx_id"],
                    "reviewer_id": reviewer_id,
                    "recommendation_hash_reviewed": recorded["recommendation_hash"],
                    "review_source": "codex_background_agent",
                    "reviewer_mode": "read_only",
                    "tool_capabilities": {"write_tools_enabled": False},
                    "write_attempts": 0,
                    "score": 10,
                    "approve": True,
                    "rationale": "Recommendation is data-only and references symbolic action IDs.",
                },
        )
        self.assertFalse((Path(tx["tx_dir"]) / "trusted-approval-nonce.json").exists())
        self.assertTrue((Path(tx["tx_dir"]) / "trusted-approval-nonce.public.json").exists())
        self.assertTrue((Path(tx["tx_dir"]) / "trusted-provenance-key.public.json").exists())
        persisted_state = json.loads((Path(tx["tx_dir"]) / "state.json").read_text(encoding="utf-8"))
        self.assertNotIn("trusted_provenance_key", persisted_state)
        self.assertNotIn("trusted_provenance_keys", persisted_state)
        self.approve_closeout(
            repo,
            tx,
            {
                "tx_id": tx["tx_id"],
                "recommendation_hash": recorded["recommendation_hash"],
                "approval_source": "local_interactive_cli",
                "approved_action_ids": ["commit_unit_commit"],
                "approved_commit_unit_ids": [unit_id],
                "approved_candidate_ids": [],
                "risk_acceptance": "Local test approves the data-only closeout recommendation.",
            },
        )
        return tx, unit_id

    def test_closeout_transaction_requires_data_only_codex_review_and_readonly_strangers(self) -> None:
        repo = self.init_repo()
        (repo / "work.py").write_text("print('work')\n", encoding="utf-8")
        tx = open_transaction(repo)
        packet = json.loads((Path(tx["tx_dir"]) / "decision-packet.json").read_text(encoding="utf-8"))
        self.assertEqual(tx["state"]["state"], "awaiting_codex_review")
        self.assertTrue(packet["dirty_commit_units"])
        self.assertIn("closeout-transaction", IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS)
        self.assertIn("commit-unit", IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS)
        self.assertIn("merge-readiness", IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS)
        self.assertIn("publish-target", IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS)
        self.assertIn("prune-after-publish", IMPLEMENTED_CLOSEOUT_CANDIDATE_KINDS)
        self.assertIn("commit_unit_commit", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("publish_pr", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("publish_direct_branch", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("local_merge", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        self.assertIn("prune_after_publish", IMPLEMENTED_CLOSEOUT_ACTION_IDS)
        with self.assertRaises(HygieneError):
            record_codex_recommendation(
                repo,
                tx["tx_id"],
                self.signed(tx, "codex_recommendation", {
                    "tx_id": tx["tx_id"],
                    "decision_packet_hash": tx["decision_packet_hash"],
                    "actions": [{"action_id": "commit_unit_commit", "command": "git commit -am bad"}],
                }),
                provenance_key=tx["trusted_provenance_keys"]["codex_recommendation"],
            )
        with self.assertRaises(HygieneError):
            record_codex_recommendation(
                repo,
                tx["tx_id"],
                self.signed(tx, "codex_recommendation", {
                    "tx_id": tx["tx_id"],
                    "decision_packet_hash": tx["decision_packet_hash"],
                    "actions": [{"action_id": "ask", "note": "unknown nested key"}],
                }),
                provenance_key=tx["trusted_provenance_keys"]["codex_recommendation"],
            )
        with self.assertRaises(HygieneError):
            record_codex_recommendation(
                repo,
                tx["tx_id"],
                self.signed(tx, "codex_recommendation", {
                    "tx_id": tx["tx_id"],
                    "decision_packet_hash": tx["decision_packet_hash"],
                    "actions": [{"action_id": "commit_unit_commit", "commit_unit_id": "commit-unit:missing"}],
                }),
                provenance_key=tx["trusted_provenance_keys"]["codex_recommendation"],
            )
        with self.assertRaises(HygieneError):
            record_codex_recommendation(
                repo,
                tx["tx_id"],
                self.signed(tx, "codex_recommendation", {
                    "tx_id": tx["tx_id"],
                    "decision_packet_hash": tx["decision_packet_hash"],
                    "actions": [],
                    "cleanup_actions": [{"action_id": "worktree_remove", "candidate_id": "worktree:missing"}],
                }),
                provenance_key=tx["trusted_provenance_keys"]["codex_recommendation"],
            )
        with self.assertRaises(HygieneError):
            record_codex_recommendation(
                repo,
                tx["tx_id"],
                self.signed(tx, "codex_recommendation", {
                    "tx_id": tx["tx_id"],
                    "decision_packet_hash": tx["decision_packet_hash"],
                    "actions": [{"action_id": "publish_pr"}],
                }),
                provenance_key=tx["trusted_provenance_keys"]["codex_recommendation"],
            )

    def test_closeout_approval_and_apply_validation_are_revalidated(self) -> None:
        repo = self.init_repo()
        tx, _unit_id = self.approved_closeout(repo)
        status = transaction_status(repo, tx["tx_id"])
        self.assertEqual(status["state"]["state"], "approved")
        self.assertEqual(status["review_count"], 2)
        validation = self.validate_apply(repo, tx)
        self.assertEqual(validation["status"], "validated")
        self.assertEqual(validation["preflight_results"]["candidate_ids_revalidated"], [])
        handoff = json.loads((Path(tx["tx_dir"]) / "executor-handoff.json").read_text(encoding="utf-8"))
        self.assertEqual(handoff["boundary"], "validation_only_not_completion")
        self.assertIn("raw shell", handoff["forbidden_inputs"])
        explained = transaction_status(repo, tx["tx_id"], explain=True)
        self.assertIn("validation_boundary", explained["explain"])
        events = [
            json.loads(line)
            for line in (Path(tx["tx_dir"]) / "events.jsonl").read_text(encoding="utf-8").splitlines()
            if line.strip()
        ]
        self.assertTrue(all("event_hash" in event for event in events))
        for previous, current in zip(events, events[1:]):
            self.assertEqual(current["previous_event_hash"], previous["event_hash"])

    def test_closeout_apply_validation_blocks_when_dirty_file_changes(self) -> None:
        repo = self.init_repo()
        tx, _unit_id = self.approved_closeout(repo)
        (repo / "work.py").write_text("print('changed after approval')\n", encoding="utf-8")
        with self.assertRaises(HygieneError):
            self.validate_apply(repo, tx)

    def test_closeout_apply_validation_blocks_when_event_chain_is_tampered(self) -> None:
        repo = self.init_repo()
        tx, _unit_id = self.approved_closeout(repo)
        events_path = Path(tx["tx_dir"]) / "events.jsonl"
        lines = events_path.read_text(encoding="utf-8").splitlines()
        first = json.loads(lines[0])
        first["event"] = "tampered"
        lines[0] = json.dumps(first, sort_keys=True)
        events_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        with self.assertRaises(HygieneError):
            self.validate_apply(repo, tx)

    def test_closeout_apply_validation_blocks_when_accepted_review_changes_or_disappears(self) -> None:
        repo = self.init_repo()
        tx, _unit_id = self.approved_closeout(repo)
        review_file = sorted(Path(tx["tx_dir"]).glob("agent-review-*.json"))[0]
        review = json.loads(review_file.read_text(encoding="utf-8"))
        review["score"] = 1
        review_file.write_text(json.dumps(review, indent=2), encoding="utf-8")
        with self.assertRaises(HygieneError):
            self.validate_apply(repo, tx)

        shutil.rmtree(repo, ignore_errors=True)
        repo = self.init_repo()
        tx, _unit_id = self.approved_closeout(repo)
        review_file = sorted(Path(tx["tx_dir"]).glob("agent-review-*.json"))[0]
        review_file.unlink()
        with self.assertRaises(HygieneError):
            self.validate_apply(repo, tx)

    def test_closeout_apply_validation_blocks_when_approval_manifest_is_rewritten(self) -> None:
        repo = self.init_repo()
        tx, _unit_id = self.approved_closeout(repo)
        tx_dir = Path(tx["tx_dir"])
        for path in tx_dir.glob("agent-review-*.json"):
            path.unlink()
        approval_path = tx_dir / "approval.json"
        state_path = tx_dir / "state.json"
        approval = json.loads(approval_path.read_text(encoding="utf-8"))
        state = json.loads(state_path.read_text(encoding="utf-8"))
        approval["accepted_review_hashes"] = []
        approval.pop("approval_hash", None)
        approval["approval_hash"] = tx_hash(approval)
        state["accepted_review_hashes"] = []
        state["approval_hash"] = approval["approval_hash"]
        approval_path.write_text(json.dumps(approval, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        state_path.write_text(json.dumps(state, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        with self.assertRaises(HygieneError):
            self.validate_apply(repo, tx)

    def test_closeout_readonly_review_and_trusted_approval_are_enforced(self) -> None:
        repo = self.init_repo()
        (repo / "work.py").write_text("print('work')\n", encoding="utf-8")
        tx = open_transaction(repo)
        recorded = self.record_recommendation(
            repo,
            tx,
            {
                "tx_id": tx["tx_id"],
                "decision_packet_hash": tx["decision_packet_hash"],
                "actions": [{"action_id": "ask"}],
            },
        )
        with self.assertRaises(HygieneError):
            record_agent_review(
                repo,
                tx["tx_id"],
                {
                    "tx_id": tx["tx_id"],
                    "reviewer_id": "unsigned",
                    "recommendation_hash_reviewed": recorded["recommendation_hash"],
                    "review_source": "codex_background_agent",
                    "reviewer_mode": "read_only",
                    "tool_capabilities": {"write_tools_enabled": False},
                    "write_attempts": 0,
                    "score": 10,
                    "approve": True,
                },
                provenance_key=tx["trusted_provenance_keys"]["agent_review"],
            )
        with self.assertRaises(HygieneError):
            record_agent_review(
                repo,
                tx["tx_id"],
                self.signed(tx, "agent_review", {
                    "tx_id": tx["tx_id"],
                    "reviewer_id": "write-capable",
                    "recommendation_hash_reviewed": recorded["recommendation_hash"],
                    "review_source": "codex_background_agent",
                    "reviewer_mode": "read_only",
                    "tool_capabilities": {"write_tools_enabled": True},
                    "write_attempts": 0,
                    "score": 10,
                    "approve": True,
                }),
                provenance_key=tx["trusted_provenance_keys"]["agent_review"],
            )
        with self.assertRaises(HygieneError):
            record_agent_review(
                repo,
                tx["tx_id"],
                self.signed(tx, "agent_review", {
                    "tx_id": tx["tx_id"],
                    "reviewer_id": "malformed",
                    "recommendation_hash_reviewed": recorded["recommendation_hash"],
                    "review_source": "codex_background_agent",
                    "reviewer_mode": "read_only",
                    "tool_capabilities": {"write_tools_enabled": False},
                    "write_attempts": "not-an-int",
                    "score": 10,
                    "approve": True,
                }),
                provenance_key=tx["trusted_provenance_keys"]["agent_review"],
            )
        with self.assertRaises(HygieneError):
            record_agent_review(
                repo,
                tx["tx_id"],
                self.signed(tx, "agent_review", {
                    "tx_id": tx["tx_id"],
                    "reviewer_id": "malformed-approve",
                    "recommendation_hash_reviewed": recorded["recommendation_hash"],
                    "review_source": "codex_background_agent",
                    "reviewer_mode": "read_only",
                    "tool_capabilities": {"write_tools_enabled": False},
                    "write_attempts": 0,
                    "score": 10,
                    "approve": "not-bool",
                }),
                provenance_key=tx["trusted_provenance_keys"]["agent_review"],
            )
        recorded_review = self.record_review(
            repo,
            tx,
            {
                "tx_id": tx["tx_id"],
                "reviewer_id": "../escape",
                "recommendation_hash_reviewed": recorded["recommendation_hash"],
                "review_source": "codex_background_agent",
                "reviewer_mode": "read_only",
                "tool_capabilities": {"write_tools_enabled": False},
                "write_attempts": 0,
                "score": 10,
                "approve": True,
            },
        )
        self.assertFalse((Path(tx["tx_dir"]).parent / "escape.json").exists())
        self.assertTrue(any(path.name.startswith("agent-review-") for path in Path(tx["tx_dir"]).glob("agent-review-*.json")))
        self.assertEqual(recorded_review["reviewer_id"], "../escape")
        nonce = tx["trusted_approval_nonce"]
        with self.assertRaises(HygieneError):
            approve_transaction(
                repo,
                tx["tx_id"],
                self.signed(tx, "approval", {
                    "tx_id": tx["tx_id"],
                    "recommendation_hash": recorded["recommendation_hash"],
                    "approval_source": "untrusted_dashboard",
                    "approved_action_ids": ["ask"],
                    "approved_commit_unit_ids": [],
                    "approved_candidate_ids": [],
                    "review_waiver": {"risk_acceptance": "test waiver"},
                }),
                nonce,
                provenance_key=tx["trusted_provenance_keys"]["approval"],
                recommendation_provenance_key=tx["trusted_provenance_keys"]["codex_recommendation"],
                review_provenance_key=tx["trusted_provenance_keys"]["agent_review"],
            )
        with self.assertRaises(HygieneError):
            approve_transaction(
                repo,
                tx["tx_id"],
                self.signed(tx, "approval", {
                    "tx_id": tx["tx_id"],
                    "recommendation_hash": recorded["recommendation_hash"],
                    "approval_source": "local_interactive_cli",
                    "approved_action_ids": ["ask"],
                    "approved_commit_unit_ids": [],
                    "approved_candidate_ids": [],
                }),
                nonce,
                provenance_key=tx["trusted_provenance_keys"]["agent_review"],
                recommendation_provenance_key=tx["trusted_provenance_keys"]["codex_recommendation"],
                review_provenance_key=tx["trusted_provenance_keys"]["agent_review"],
            )

    def test_closeout_disabled_waiver_cannot_override_blocking_review(self) -> None:
        repo = self.init_repo()
        (repo / "work.py").write_text("print('work')\n", encoding="utf-8")
        tx = open_transaction(repo)
        recorded = self.record_recommendation(
            repo,
            tx,
            {
                "tx_id": tx["tx_id"],
                "decision_packet_hash": tx["decision_packet_hash"],
                "actions": [{"action_id": "ask"}],
            },
        )
        for reviewer_id, score, approve in [("stranger-a", 10, True), ("stranger-b", 2, False)]:
            self.record_review(
                repo,
                tx,
                {
                    "tx_id": tx["tx_id"],
                    "reviewer_id": reviewer_id,
                    "recommendation_hash_reviewed": recorded["recommendation_hash"],
                    "review_source": "codex_background_agent",
                    "reviewer_mode": "read_only",
                    "tool_capabilities": {"write_tools_enabled": False},
                    "write_attempts": 0,
                    "score": score,
                    "approve": approve,
                },
            )
        with self.assertRaises(HygieneError):
            self.approve_closeout(
                repo,
                tx,
                {
                    "tx_id": tx["tx_id"],
                    "recommendation_hash": recorded["recommendation_hash"],
                    "approval_source": "local_interactive_cli",
                    "approved_action_ids": ["ask"],
                    "approved_commit_unit_ids": [],
                    "approved_candidate_ids": [],
                    "review_waiver": {"risk_acceptance": "try to override blocker"},
                },
            )

    def test_closeout_required_review_count_is_config_driven(self) -> None:
        repo = self.init_repo()
        config_path = repo / "tools" / "repo-hygiene" / "hygiene.config.json"
        config = json.loads(config_path.read_text(encoding="utf-8"))
        config["closeout"]["required_read_only_reviewers"] = 3
        config_path.write_text(json.dumps(config, indent=2), encoding="utf-8")
        (repo / "work.py").write_text("print('work')\n", encoding="utf-8")
        tx = open_transaction(repo)
        recorded = self.record_recommendation(
            repo,
            tx,
            {
                "tx_id": tx["tx_id"],
                "decision_packet_hash": tx["decision_packet_hash"],
                "actions": [{"action_id": "ask"}],
            },
        )
        for reviewer_id in ["stranger-a", "stranger-b"]:
            self.record_review(
                repo,
                tx,
                {
                    "tx_id": tx["tx_id"],
                    "reviewer_id": reviewer_id,
                    "recommendation_hash_reviewed": recorded["recommendation_hash"],
                    "review_source": "codex_background_agent",
                    "reviewer_mode": "read_only",
                    "tool_capabilities": {"write_tools_enabled": False},
                    "write_attempts": 0,
                    "score": 10,
                    "approve": True,
                },
            )
        with self.assertRaises(HygieneError):
            self.approve_closeout(
                repo,
                tx,
                {
                    "tx_id": tx["tx_id"],
                    "recommendation_hash": recorded["recommendation_hash"],
                    "approval_source": "local_interactive_cli",
                    "approved_action_ids": ["ask"],
                    "approved_commit_unit_ids": [],
                    "approved_candidate_ids": [],
                },
            )

    def test_closeout_approval_counts_only_event_recorded_review_artifacts(self) -> None:
        repo = self.init_repo()
        (repo / "work.py").write_text("print('work')\n", encoding="utf-8")
        tx = open_transaction(repo)
        recorded = self.record_recommendation(
            repo,
            tx,
            {
                "tx_id": tx["tx_id"],
                "decision_packet_hash": tx["decision_packet_hash"],
                "actions": [{"action_id": "ask"}],
            },
        )
        self.record_review(
            repo,
            tx,
            {
                "tx_id": tx["tx_id"],
                "reviewer_id": "stranger-a",
                "recommendation_hash_reviewed": recorded["recommendation_hash"],
                "review_source": "codex_background_agent",
                "reviewer_mode": "read_only",
                "tool_capabilities": {"write_tools_enabled": False},
                "write_attempts": 0,
                "score": 10,
                "approve": True,
            },
        )
        fake = {
            "schema_version": "1.0",
            "created_at": "2026-05-04T00:00:00+00:00",
            **self.signed(
                tx,
                "agent_review",
                {
                    "tx_id": tx["tx_id"],
                    "reviewer_id": "stranger-b",
                    "recommendation_hash_reviewed": recorded["recommendation_hash"],
                    "review_source": "codex_background_agent",
                    "reviewer_mode": "read_only",
                    "tool_capabilities": {"write_tools_enabled": False},
                    "write_attempts": 0,
                    "score": 10,
                    "approve": True,
                },
            ),
        }
        fake["review_hash"] = tx_hash(fake)
        (Path(tx["tx_dir"]) / "agent-review-fake.json").write_text(json.dumps(fake, indent=2), encoding="utf-8")
        with self.assertRaises(HygieneError):
            self.approve_closeout(
                repo,
                tx,
                {
                    "tx_id": tx["tx_id"],
                    "recommendation_hash": recorded["recommendation_hash"],
                    "approval_source": "local_interactive_cli",
                    "approved_action_ids": ["ask"],
                    "approved_commit_unit_ids": [],
                    "approved_candidate_ids": [],
                },
            )

    def test_closeout_reviews_must_match_current_recommendation_hash(self) -> None:
        repo = self.init_repo()
        (repo / "work.py").write_text("print('work')\n", encoding="utf-8")
        tx = open_transaction(repo)
        first = self.record_recommendation(
            repo,
            tx,
            {
                "tx_id": tx["tx_id"],
                "decision_packet_hash": tx["decision_packet_hash"],
                "summary": "First recommendation.",
                "actions": [{"action_id": "ask"}],
            },
        )
        for reviewer_id in ["stranger-a", "stranger-b"]:
            self.record_review(
                repo,
                tx,
                {
                    "tx_id": tx["tx_id"],
                    "reviewer_id": reviewer_id,
                    "recommendation_hash_reviewed": first["recommendation_hash"],
                    "review_source": "codex_background_agent",
                    "reviewer_mode": "read_only",
                    "tool_capabilities": {"write_tools_enabled": False},
                    "write_attempts": 0,
                    "score": 10,
                    "approve": True,
                },
            )
        second = self.record_recommendation(
            repo,
            tx,
            {
                "tx_id": tx["tx_id"],
                "decision_packet_hash": tx["decision_packet_hash"],
                "summary": "Replacement recommendation.",
                "actions": [{"action_id": "ask"}],
            },
        )
        with self.assertRaises(HygieneError):
            self.approve_closeout(
                repo,
                tx,
                {
                    "tx_id": tx["tx_id"],
                    "recommendation_hash": second["recommendation_hash"],
                    "approval_source": "local_interactive_cli",
                    "approved_action_ids": ["ask"],
                    "approved_commit_unit_ids": [],
                    "approved_candidate_ids": [],
                },
            )

    def test_closeout_publish_policy_is_enforced_from_config(self) -> None:
        repo = self.init_repo()
        git(repo, "checkout", "-b", "topic")
        (repo / "feature.py").write_text("print('feature')\n", encoding="utf-8")
        git(repo, "add", "feature.py")
        git(repo, "commit", "-m", "feature")
        with self.assertRaises(HygieneError):
            open_transaction(repo, publish_mode="pr_only", publish_remote="origin")
        with self.assertRaises(HygieneError):
            open_transaction(repo, publish_mode="direct_push_branch", publish_remote="fork")
        git(repo, "checkout", "-b", "codex/publish-ready")
        ok = open_transaction(repo, publish_mode="pr_only", publish_remote="fork")
        self.assertEqual(ok["state"]["publish_mode"], "pr_only")

    def test_closeout_auto_trigger_opens_transaction_for_clean_feature_branch(self) -> None:
        repo = self.init_repo()
        git(
            repo,
            "add",
            "tools/repo-hygiene/hygiene.config.json",
            "tools/repo-hygiene/POLICY.md",
            "tools/repo-hygiene/closeout.contract.json",
        )
        git(repo, "commit", "-m", "add hygiene policy")
        git(repo, "checkout", "-b", "codex/ready")
        (repo / "feature.py").write_text("print('ready')\n", encoding="utf-8")
        git(repo, "add", "feature.py")
        git(repo, "commit", "-m", "ready feature")
        result = evaluate_closeout_triggers(repo, open_if_triggered=True)
        self.assertTrue(result["triggered"])
        self.assertEqual(result["opened_transaction"]["state"]["state"], "awaiting_codex_review")
        latest = json.loads((repo / ".claude-state" / "repo-hygiene" / "triggers" / "latest.json").read_text(encoding="utf-8"))
        self.assertNotIn("trusted_approval_nonce", latest["opened_transaction"])
        self.assertNotIn("trusted_provenance_keys", latest["opened_transaction"])
        self.assertIn("clean_feature_branch_ready_to_publish", [signal["id"] for signal in result["signals"]])
        self.assertIn("dirty_current_work", IMPLEMENTED_CLOSEOUT_TRIGGER_SIGNAL_IDS)
        self.assertIn("dirty_generated_only", IMPLEMENTED_CLOSEOUT_TRIGGER_SIGNAL_IDS)
        self.assertIn("clean_feature_branch_ready_to_publish", IMPLEMENTED_CLOSEOUT_TRIGGER_SIGNAL_IDS)
        self.assertIn("hygiene_cleanup_recommendations", IMPLEMENTED_CLOSEOUT_TRIGGER_SIGNAL_IDS)
        second = evaluate_closeout_triggers(repo, open_if_triggered=True)
        self.assertFalse(second["triggered"])
        self.assertEqual(len(second["active_transactions"]), 1)

    def test_config_paths_must_stay_repo_relative_and_state_under_claude_state(self) -> None:
        repo = self.init_repo()
        config_path = repo / "tools" / "repo-hygiene" / "hygiene.config.json"
        config = json.loads(config_path.read_text(encoding="utf-8"))
        config["state_root"] = "../outside"
        config_path.write_text(json.dumps(config, indent=2), encoding="utf-8")
        with self.assertRaises(HygieneError):
            load_config(repo)

    def test_load_bearing_registered_worktree_is_not_removal_candidate(self) -> None:
        repo = self.init_repo()
        wt = repo / ".claude" / "worktrees" / "registered"
        git(repo, "worktree", "add", str(wt), "-b", "registered-topic")
        scan = run_scan(repo, trust_local_base=True)
        candidate = next(c for c in scan["plan"]["candidates"] if c["kind"] == "worktree" and c.get("path") == str(wt.resolve()))
        self.assertEqual(candidate["risk_tier"], "R4")
        self.assertNotIn("worktree_remove", candidate["allowed_actions"])
        self.assertEqual(candidate["never_allowed_reason"], "load-bearing worktree root")

    def test_reparse_or_symlink_orphan_is_refused_before_inventory(self) -> None:
        repo = self.init_repo()
        link = repo / ".claude" / "worktrees" / "linked"
        link.mkdir(parents=True)
        (link / "would-be-skipped.cpp").write_text("int outside;\n", encoding="utf-8")

        def fake_reparse(path: Path) -> bool:
            return Path(path).name == "linked"

        with patch("tools.repo_hygiene.core.is_reparse_point", side_effect=fake_reparse):
            scan = run_scan(repo)
        candidate = next(c for c in scan["plan"]["candidates"] if c["kind"] == "orphan-dir" and c["title"].endswith(": linked"))
        self.assertEqual(candidate["risk_tier"], "R4")
        self.assertNotIn("orphan_quarantine", candidate["allowed_actions"])
        self.assertTrue(candidate["evidence"]["is_reparse_point"])
        self.assertTrue(candidate["evidence"]["inventory"]["refused_reparse_point"])

    # LANE-RETIRE-LIVE-DETACHED-DRIVER-GUARD-1: apply_worktree_remove asks the shared live-reference guard (Get-WorktreeLiveRefusal in
    # tools/coordination/Retire-LaneWorktree.ps1) right before `git worktree remove`. The guard's process table is faked here.
    def test_worktree_live_refusal_is_none_when_the_guard_answers_free(self) -> None:
        from .core import worktree_live_refusal

        calls = []

        def runner(args, **kw):
            calls.append((args, kw))
            return subprocess.CompletedProcess(args, 0, stdout="FREE\n", stderr="")

        self.assertIsNone(worktree_live_refusal(Path("C:/r"), Path("C:/mlvtmp/lane-X-1"), runner=runner))
        self.assertEqual(calls[0][1]["env"]["MLV_GUARD_PATH"], str(Path("C:/mlvtmp/lane-X-1")))
        self.assertEqual(calls[0][1]["env"]["MLV_GUARD_RUNS"], str(Path("C:/r") / ".claude-state" / "fleet-runs"))

    def test_worktree_live_refusal_returns_the_typed_refusal(self) -> None:
        from .core import worktree_live_refusal

        refusal = {"reason": "live-driver", "processId": 43484, "via": "rundir-pid:venue-cpu17v9-ab.pid",
                   "matchedPath": "C:\\run", "line": "REFUSED worktree-removal reason=live-driver pid=43484"}

        def runner(args, **kw):
            return subprocess.CompletedProcess(args, 0, stdout=json.dumps(refusal) + "\n", stderr="")

        self.assertEqual(worktree_live_refusal(Path("C:/r"), Path("C:/mlvtmp/lane-X-1"), runner=runner), refusal)

    def test_worktree_live_refusal_fails_closed_on_every_unknown(self) -> None:
        from .core import worktree_live_refusal

        def nonzero(args, **kw):
            return subprocess.CompletedProcess(args, 1, stdout="", stderr="boom")

        def garbage(args, **kw):
            return subprocess.CompletedProcess(args, 0, stdout="not json\n", stderr="")

        def timeout(args, **kw):
            raise subprocess.TimeoutExpired(args, 1)

        for runner in (nonzero, garbage, timeout):
            r = worktree_live_refusal(Path("C:/r"), Path("C:/mlvtmp/lane-X-1"), runner=runner)
            self.assertEqual(r["reason"], "census-failed", runner.__name__)
        with patch("tools.repo_hygiene.core.shutil.which", return_value=None):
            self.assertEqual(worktree_live_refusal(Path("C:/r"), Path("C:/mlvtmp/lane-X-1"))["reason"], "census-failed")

    def test_apply_worktree_remove_refuses_a_live_reference_and_never_runs_git_remove(self) -> None:
        from .core import apply_worktree_remove

        repo = self.init_repo()
        wt = repo.parent / f"{repo.name}-lane-X-1"
        git(repo, "worktree", "add", "--detach", str(wt))
        self.addCleanup(lambda: subprocess.run(["git", "-C", str(repo), "worktree", "remove", "--force", str(wt)], capture_output=True))
        refusal = {"reason": "live-driver", "line": "REFUSED worktree-removal reason=live-driver pid=43484"}
        with patch("tools.repo_hygiene.core.worktree_live_refusal", return_value=refusal) as guard:
            with self.assertRaises(HygieneError) as ctx:
                apply_worktree_remove(repo, load_config(repo), {"path": str(wt)})
        guard.assert_called_once()
        self.assertIn("reason=live-driver", str(ctx.exception))
        self.assertTrue(wt.exists(), "a refused worktree must not be removed")


if __name__ == "__main__":
    unittest.main()
