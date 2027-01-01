import concurrent.futures
import hashlib
import http.server
import io
import itertools
import json
import os
import re
import shlex
import shutil
import socket
import subprocess
import sys
import tempfile
import textwrap
import threading
import time
import unittest
import zipfile
from collections import Counter
from pathlib import Path
from unittest.mock import patch

from jsonschema import Draft202012Validator

from .autonomous_golden_authority import (
    signer_commitment,
    validate_promotion_receipt_semantics,
    validate_signer_receipt_semantics,
)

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
    apply_generated_prune,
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


# CI-CHECKOUT-STALL-BOUND-1. On 2026-12-25 three hosted jobs hung in the checkout's `git fetch`
# until their 30 or 50 minute job limit cancelled them. actions/checkout repeats a fetch that
# FAILS (three attempts, 10-20 s apart) but waits for ever on one that HANGS, so git itself has
# to give up on a stalled transfer. The step limit is the backstop for any other wait. It leaves
# room for two stalled tries, their pauses AND then the slowest successful checkout measured on
# 2026-12-25 (1015 s): 1295 s in all. A checkout that needs more than the limit in all is cut,
# also when it is still moving.
CHECKOUT_STEP_MINUTES = 25
# A job this short is itself the hard end; a shorter step limit would cut a checkout it allows.
CHECKOUT_SHORT_JOB_MINUTES = 10
CHECKOUT_STALL_ENV = {"GIT_HTTP_LOW_SPEED_LIMIT": "1000", "GIT_HTTP_LOW_SPEED_TIME": "120"}
# The pinned action's retry loop (three tries, 10 to 20 s apart) and the slowest good checkout.
CHECKOUT_FETCH_TRIES = 3
CHECKOUT_RETRY_PAUSE_SECONDS = 20
CHECKOUT_SLOWEST_GOOD_SECONDS = 1015
# There is no YAML parser in the hygiene dependencies, so a checkout step is accepted in this one
# written form and nothing else: any other key (`if`, `continue-on-error`, `ssh-key`, which would
# leave HTTP) or spelling is refused rather than interpreted. A drift lint, not a YAML reader.
CHECKOUT_STEP_FORM = re.compile(
    r"(name: [^\n]+\n)?"
    r"uses: actions/checkout@[0-9a-f]{40}( # v[0-9.]+)?\n"
    r"with:\n"
    r"  persist-credentials: false\n"
    # One commit or the full history (0). A huge depth is the full history too, and `00` reads as 0.
    r"(  fetch-depth: (?P<depth>[01])\n)?"
    r"(  ref: \$\{\{ env\.[A-Z_]+ \}\}\n)?"
    r"(timeout-minutes: (?P<limit>[0-9]{1,4})\n)?"
    r"env:\n" + "".join(f'  {name}: "{value}"\n' for name, value in CHECKOUT_STALL_ENV.items())
)
# A full-history checkout needs the watchdog step directly before it. The one exception: the router
# job as a whole may take 10 minutes, which is less than the watchdog's own 25 minutes.
CHECKOUT_UNWATCHED_JOB = "protected-check-route"


# r6: the 25 minute limit still let one hung fetch use the whole step (job 160816458455), so each
# full-history job of tests.yml first fetches by itself under a watchdog. The script stands in each
# of the seven steps: a top-level `env` is refused by required_context_skip_problems.
PREFETCH_STEP_NAME = "Fetch the full history under a stall watchdog"
PREFETCH_STALL_SECONDS = 120
PREFETCH_POLL_SECONDS = 5
PREFETCH_PAUSE_SECONDS = 15
PREFETCH_TRIES = 3
# r10: the same limit as a checkout. With 20 minutes a fetch that worked for 200 s, failed by itself and
# then took 1015 s was cut, although it got through on master.
PREFETCH_STEP_MINUTES = CHECKOUT_STEP_MINUTES
# r13: all three tries stand in one run, a child process of the step's script, and there are at most two.
# Job 161314054012 stood in the step for its 25 minutes and printed nothing.
# r28: a run is stopped when it gives no sign of life for this long, not when it is old: a limit of 600 s for
# the whole run cut a fetch of 1015 s that still moved, twice.
PREFETCH_SILENT_SECONDS = 180
PREFETCH_RUNS = 2
# The longest time between two signs of a run that fetches, with the two allowances below: its evidence.
PREFETCH_LONGEST_GAP_SECONDS = 30
# Allowances, not settings of the script: one look at the tree, and evidence plus stop and clean-up.
PREFETCH_LOOK_SECONDS = 1
PREFETCH_EVIDENCE_SECONDS = 30
PREFETCH_JOBS = (
    "repo-hygiene-python-ubuntu-shard",
    "repo-hygiene-python-windows-shard",
    "repo-hygiene-python-windows-containment",
    "repo-hygiene-python-windows-coordination-heavy",
    "repo-hygiene-python-windows-slot-heavy",
    "repo-hygiene-python-windows-guardrails-heavy",
    "repo-hygiene-python-windows-unittest-heavy",
)
# r8: the step's own `env`, so that no value from the job, the workflow or an earlier step gets in.
PREFETCH_ENV = {
    "PREFETCH_STALL_SECONDS": PREFETCH_STALL_SECONDS,
    "PREFETCH_POLL_SECONDS": PREFETCH_POLL_SECONDS,
    "PREFETCH_PAUSE_SECONDS": PREFETCH_PAUSE_SECONDS,
    "PREFETCH_SILENT_SECONDS": PREFETCH_SILENT_SECONDS,
}
# r8: the text of the step, from its name to the end of `run`, with LF line ends. One edit of all seven
# copies would pass a comparison of the copies.
PREFETCH_STEP_SHA256 = "156ed720053cf94c6ce29dd3c019c63728dd047172783af38a54c28410835d5d"

# r8: the inputs of every checkout step that the guard covers, by workflow and job. Another `ref`
# tests another commit than the one the job reports on.
CHECKOUT_INPUTS = {
    ("Linux.yml", "build"): "persist-credentials: false",
    ("Windows.yml", "cuda-backend"): "persist-credentials: false",
    ("Windows.yml", "build"): "persist-credentials: false",
    ("macOS-Arm64-compile.yml", "compile"): "persist-credentials: false",
    ("macOS-Arm64.yml", "build"): "persist-credentials: false",
    ("macOS-Intel.yml", "build"): "persist-credentials: false",
    ("tests.yml", CHECKOUT_UNWATCHED_JOB): "persist-credentials: false, fetch-depth: 0, ref: ${{ env.ROUTER_HEAD }}",
    **{("tests.yml", job): "persist-credentials: false, fetch-depth: 0" for job in PREFETCH_JOBS},
    ("tests.yml", "windows-product-oracles-part"): (
        "persist-credentials: false, fetch-depth: 1, ref: ${{ env.EXPECTED_ROUTE_HEAD }}"
    ),
    ("tests.yml", "windows-gui-pilot"): "persist-credentials: false, fetch-depth: 1, ref: ${{ env.EXPECTED_ROUTE_HEAD }}",
    ("tests.yml", "batch-compile"): "persist-credentials: false, fetch-depth: 1",
}


def checkout_input_problems(workflow_name: str, workflow_text: str) -> list[str]:
    """Where the checkout inputs of a workflow in the form of checkout_bound_problems are not the pinned ones."""
    lines = [
        line.rstrip() + "\n"
        for line in workflow_text.replace("\r\n", "\n").split("\n")
        if line.strip() and not line.lstrip().startswith("#")
    ]
    jobs = re.split(r"(?m)^  ([^\s:]+):.*\n", "".join(lines).split("\njobs:\n", 1)[-1])
    step = re.compile(r"(?m)^ *(?:- +)?uses: actions/checkout@.*\n( +)with:\n((?:\1 +.*\n)+)")
    found = sorted(
        (job, ", ".join(entry.strip() for entry in inputs.splitlines()))
        for job, body in zip(jobs[1::2], jobs[2::2])
        for _, inputs in step.findall(body)
    )
    pinned = sorted((job, inputs) for (name, job), inputs in CHECKOUT_INPUTS.items() if name == workflow_name)
    return [] if found == pinned else [f"checkout inputs are {found}, pinned in CHECKOUT_INPUTS are {pinned}"]


def prefetch_cut_bound(stall: float, poll: float, look: float) -> float:
    """The longest time from the last movement of a fetch to the end of the look that finds it still."""
    return stall + 2 * poll + 4 * look


def prefetch_cut_seconds() -> int:
    """The longest time that a try takes when it stalls at its start and is cut.

    r10: after the evidence there is one reading and then one ordinary look, a whole poll later.
    """
    still = prefetch_cut_bound(PREFETCH_STALL_SECONDS, PREFETCH_POLL_SECONDS, PREFETCH_LOOK_SECONDS)
    return int(still) + PREFETCH_EVIDENCE_SECONDS + PREFETCH_POLL_SECONDS + 2 * PREFETCH_LOOK_SECONDS


def prefetch_steps(workflow_text: str) -> dict[str, list[str]]:
    """Each job id of the workflow with the prefetch steps written in it."""
    jobs = re.split(r"(?m)^  ([a-z0-9-]+):\n", workflow_text[workflow_text.index("\njobs:\n") :])
    step = re.compile(r"(?m)^      - name: " + re.escape(PREFETCH_STEP_NAME) + r"\n(?:       [^\n]*\n)+")
    return {name: step.findall(body) for name, body in zip(jobs[1::2], jobs[2::2])}


def prefetch_script(workflow_text: str) -> str:
    """The run body of the first job's prefetch step as YAML reads it, or "" when there is none."""
    found = prefetch_steps(workflow_text).get(PREFETCH_JOBS[0])
    return textwrap.dedent(found[0].split("\n        run: |\n", 1)[1]) if found else ""


def prefetch_parent(script: str) -> str:
    """The part of the script that starts and bounds the runs, without its `if`, or "" when there is none."""
    found = re.search(r"(?ms)^if \(\$args\[0\] -ne 'run'\) \{\n(.*?)^\}\n", script)
    return found.group(1) if found else ""


# r7: the step in its one accepted form. It has exactly these keys and settings, so the same `if` or
# another `env` in all seven jobs is refused too, in whatever place and spelling it is written.
PREFETCH_STEP_FORM = re.compile(
    r"      - name: " + re.escape(PREFETCH_STEP_NAME) + r"\n"
    r"(        #[^\n]*\n)*"
    r"        shell: pwsh [^\n]*\$ErrorActionPreference = 'Stop'; \$PSNativeCommandUseErrorActionPreference = \$true;[^\n]*\n"
    rf"        timeout-minutes: {PREFETCH_STEP_MINUTES}\n"
    r"(        #[^\n]*\n)*"
    r"        env:\n" + "".join(f'          {name}: "{value}"\n' for name, value in PREFETCH_ENV.items()) +
    r"        run: \|\n"
    r"(          [^\n]*\n)+"
)


def prefetch_step_sha256(step: str) -> str:
    return hashlib.sha256(step.encode("utf-8")).hexdigest()


def prefetch_wiring_problems(workflow_text: str) -> list[str]:
    """Why the seven prefetch steps are not the one accepted step, each once in each full-history job."""
    workflow_text = workflow_text.replace("\r\n", "\n")
    steps = prefetch_steps(workflow_text)
    if {job: len(found) for job, found in steps.items() if found} != dict.fromkeys(PREFETCH_JOBS, 1):
        return ["the step does not stand once in each full-history job and nowhere else"]
    problems = []
    texts = sorted({steps[job][0] for job in PREFETCH_JOBS})
    if len(texts) != 1:
        problems.append("the step is not the same in every job")
    rest = workflow_text
    for text in texts:
        rest = rest.replace(text, "")
        if prefetch_step_sha256(text) != PREFETCH_STEP_SHA256:
            problems.append(
                f"the text of the step is not the pinned one: its sha256 is {prefetch_step_sha256(text)}. If the change "
                "is wanted: make it in all seven copies, add a row to the prefetch tests that is red without it, "
                "say in the PR what changes, and then set PREFETCH_STEP_SHA256 to that value"
            )
        if not PREFETCH_STEP_FORM.fullmatch(text):
            problems.append("the step has other keys than name, shell, timeout-minutes, env and run, or another env")
        # The script takes its settings from the step's `env` alone. Windows reads their names in any case.
        if re.search(r"(?i)PREFETCH_[A-Z_]+[\"']?\s*[:=]", text.partition("        run: |\n")[2]):
            problems.append("the step sets a setting of its script")
    if "PREFETCH_" in rest.upper():
        problems.append("a setting of the script stands outside the step")
    return problems


YAML_QUOTE_END = {'"': re.compile(r'(?:[^"\\]|\\.)*"'), "'": re.compile(r"(?:[^']|'')*'(?!')")}
# A plain scalar ends at `: ` or ` #`; inside a flow collection also at a flow indicator.
YAML_PLAIN = (
    re.compile(r"(?:(?!:(?:[ \t]|$)|[ \t]#).)+"),
    re.compile(r"(?:(?!:(?:[ \t,\[\]{}]|$)|[ \t]#)[^,\[\]{}])+"),
)


def yaml_reuse_lines(workflow_text: str) -> list[int]:
    """The line numbers where a YAML anchor, alias or merge key stands as structure.

    Each lets YAML put a step into a job where no line of it is written, which a line reader cannot
    follow. No workflow needs one, so all are refused. This only tells structure from text: comments,
    quoted scalars, block scalar bodies and the further lines of a plain scalar.
    """
    found: list[int] = []
    quote = ""  # the quote of a scalar that is still open
    body = None  # a block scalar holds every line indented more than this
    plain = None  # a plain scalar goes on in every line indented more than this
    owner = key = 0  # the column of the latest `-` or key, and of the latest node
    depth = 0  # open flow collections
    for number, line in enumerate(workflow_text.replace("\r\n", "\n").split("\n"), 1):
        indent = len(line) - len(line.lstrip(" "))
        if not quote:
            if not line.strip() or (body is not None and indent > body):
                continue
            body = None
            if plain is not None and indent > plain and not line.lstrip().startswith("#"):
                continue
        plain = None
        node = True  # a node may start here
        at = 3 if not quote and re.match(r"---( |$)", line) else 0
        while at < len(line):
            char, rest = line[at], line[at:]
            spaced = rest[1:2] in ("", " ", "\t")
            if quote:
                closed = YAML_QUOTE_END[quote].match(line, at)
                if not closed:
                    break
                at, quote, node = closed.end(), "", False
            elif char in " \t":
                at += 1
            elif char == "#" and (at == 0 or line[at - 1] in " \t"):
                break
            elif node and char in "&*!":
                if char != "!":
                    found.append(number)
                at += len(re.match(r".[^\s\[\]{},]*", rest).group(0))
                node = char != "*"  # an anchor or a tag is followed by its node
            elif node and char in "\"'":
                quote, key, at = char, at, at + 1
            elif node and not depth and re.match(r"[|>][1-9+-]*(?:\s+(?:#.*)?)?$", rest):
                body = owner
                break
            elif char in "[{" and (node or depth):
                key = key if depth else at
                depth, node, at = depth + 1, True, at + 1
            elif depth and char in "]},":
                depth, node, at = depth - (char != ","), char == ",", at + 1
            elif node and char in "-?" and spaced:
                owner = key = at
                at += 1
            elif char == ":" and (spaced or (depth and (not node or rest[1:2] in (",", "]", "}")))):
                owner, node, at = key, True, at + 1
            else:
                scalar = YAML_PLAIN[bool(depth)].match(line, at)
                if not scalar:
                    at += 1
                    continue
                if scalar.group(0).rstrip() == "<<":
                    found.append(number)
                key, at, node = at, scalar.end(), False
                if not depth and line[at : at + 1] != ":":
                    plain = owner
    if quote or depth:
        found.append(number)  # never closed: the scan lost its place, so it vouches for nothing
    return found


def checkout_bound_problems(workflow_text: str) -> list[str]:
    """Why a checkout step of this workflow is not bounded in the accepted way; empty when none."""
    written = workflow_text.replace("\r\n", "\n").split("\n")
    lines = ["" if line.lstrip().startswith("#") else line.rstrip() for line in written]
    # A quoted key, a `?` key, a flow-style step or an escaped key in a flow mapping can spell
    # `uses` or any other key past a line search.
    problems = [
        f"line {index + 1}: quoted keys and flow-style steps are refused"
        for index, line in enumerate(lines)
        if re.match(r"^ *(- +)?(\"(\\.|[^\"\\])*\"|'[^']*') *:( |$)", line)
        or re.match(r"^ *- +\{", line)
        or re.match(r"^ *(- +)?\?( |$)", line)
        or re.search(r"[{,] *\"[^\"]*\\[xuU][^\"]*\" *:", line)
    ]
    # The checks below judge a step where it is written; these would run it somewhere else.
    problems += [
        f"line {number}: YAML anchors, aliases and merge keys are refused" for number in yaml_reuse_lines(workflow_text)
    ]
    # `uses` is a bare key with one plain value. A quoted, escaped or folded value can name the
    # checkout action without the search below seeing it.
    problems += [
        f"line {index + 1}: `uses` must be a bare key with one plain unquoted value"
        for index, line in enumerate(lines)
        if re.search(r"(?:^ *(?:- +)?(?:[!&]\S* +)*|[{\[,] *)uses *:", line)
        and not re.fullmatch(r" *(?:- +)?uses *: +[A-Za-z0-9_.:/@-]+( +#.*)?", line)
    ]
    # Job ids are written at two spaces and a job's keys at four, so that a line at four spaces is a
    # key of its job and never text inside one of its block scalars.
    after_jobs = next((lines[i + 1 :] for i, line in enumerate(lines) if re.match(r"^jobs:( +#.*)?$", line)), [])
    if not re.match(r"^  [^ ]", next(filter(None, after_jobs), "")):
        problems.append("`jobs:` must be followed by job ids at two spaces")
    # Under `jobs:` every line at indent 2 is a job key.
    job_starts = [i for i, line in enumerate(lines) if re.match(r"^  [^ ]", line)]
    for index, line in enumerate(lines):
        # A trailing comment that mentions the action is not a checkout.
        if "actions/checkout@" not in line.split(" #", 1)[0].lower():
            continue
        where = f"line {index + 1}"
        key_indent = len(re.match(r"^ *(- +)?", line).group(0))
        # The step starts at the nearest `-` whose first key sits in this key column, or at a lone
        # dash left of it (never the accepted form).
        start = next(
            (
                i
                for i in range(index, -1, -1)
                if (dash := re.match(r"^( *)-( +|$)", lines[i]))
                and (len(dash.group(0)) == key_indent or (not dash.group(2) and len(dash.group(1)) < key_indent))
            ),
            None,
        )
        if start is None:
            problems.append(f"{where}: the checkout step cannot be read")
            continue
        end = start + 1
        while end < len(lines) and (not lines[end] or lines[end].startswith(" " * key_indent)):
            end += 1
        step = "".join(entry[key_indent:] + "\n" for entry in lines[start:end] if entry)
        form = CHECKOUT_STEP_FORM.fullmatch(step)
        if not form:
            problems.append(f"{where}: the checkout step is not in the one accepted form (CHECKOUT_STEP_FORM)")
            continue

        job_start = max((i for i in job_starts if i < start), default=0)
        job_end = min((i for i in job_starts if i > start), default=len(lines))
        if not re.match(r"^    [^ ]", next(filter(None, lines[job_start + 1 : job_end]), "")):
            problems.append(f"{where}: the job's keys must be written at four spaces")
        job_limit = re.search(
            r"(?m)^    timeout-minutes: *([0-9]{1,4})(\s+#.*)?$", "\n".join(lines[job_start:job_end])
        )
        if job_limit is None:
            problems.append(f"{where}: the job needs its own literal timeout-minutes")
        elif int(job_limit.group(1)) <= CHECKOUT_SHORT_JOB_MINUTES:
            if form["limit"]:
                problems.append(f"{where}: a step limit here would cut a checkout the short job allows")
        elif form["limit"] != str(CHECKOUT_STEP_MINUTES) or int(job_limit.group(1)) <= CHECKOUT_STEP_MINUTES:
            problems.append(f"{where}: needs timeout-minutes: {CHECKOUT_STEP_MINUTES}, under the job's own limit")
        if form["depth"] == "0":
            routed = lines[job_start] == f"  {CHECKOUT_UNWATCHED_JOB}:"
            short = job_limit is not None and int(job_limit.group(1)) <= CHECKOUT_SHORT_JOB_MINUTES
            # All that is written from the watchdog's name to this step must be the pinned step.
            before = "\n".join(written[:start]).rstrip("\n") + "\n"
            watchdog = before[before.rfind(f"      - name: {PREFETCH_STEP_NAME}\n") :]
            if not (routed and short) and prefetch_step_sha256(watchdog) != PREFETCH_STEP_SHA256:
                problems.append(
                    f"{where}: a full-history checkout needs the pinned step `{PREFETCH_STEP_NAME}` directly before it"
                )
    return problems


# CI-MQ-SELF-HOSTED-RUNNERS-1 r3: the one runner selector in tests.yml. The repository variable is an on
# switch; the self-hosted labels are a literal, so no value can name another runner.
SELF_HOSTED_SELECTOR = (
    "${{ github.event_name == 'merge_group' && vars.CI_MQ_SELF_HOSTED == 'on' && matrix.part != 1 && "
    "fromJSON('[\"self-hosted\",\"Windows\",\"X64\",\"mlv-win-fast\"]') || 'windows-latest' }}"
)
# CI-MQ-SELF-HOSTED-PYTHON-SETUP-1 r6: the jobs that the switch moves, each with the seconds it took on our own runners
# in merge group run 52813042528, where all seven passed. Three runners must be able to finish all of them in 45
# minutes, in whatever order they are started. Every other Windows job is hosted. One that is added here must have
# passed there and brings its measured time, and the limit must still hold.
SELF_HOSTED_JOB = "windows-product-oracles-part"
SELF_HOSTED_PART_SECONDS = {2: 732, 3: 773, 4: 681, 5: 785, 6: 720, 7: 835, 8: 706}
SELF_HOSTED_RUNNERS = 3
SELF_HOSTED_LIMIT_SECONDS = 45 * 60
SELF_HOSTED_LABELS = ["self-hosted", "Windows", "X64", "mlv-win-fast"]
WINDOWS_RUNNER_JOBS = {
    "repo-hygiene-python-windows-shard",
    "repo-hygiene-python-windows-containment",
    "repo-hygiene-python-windows-coordination-heavy",
    "repo-hygiene-python-windows-slot-heavy",
    "repo-hygiene-python-windows-guardrails-heavy",
    "repo-hygiene-python-windows-unittest-heavy",
    "windows-product-oracles-part",
    "windows-gui-pilot",
    "batch-compile",
}
WINDOWS_RUNS_ON = dict.fromkeys(WINDOWS_RUNNER_JOBS, "windows-latest") | {SELF_HOSTED_JOB: SELF_HOSTED_SELECTOR}


def windows_matrix(workflow_text: str) -> list[tuple[str, dict[str, int]]]:
    """Every Windows job of tests.yml with its matrix values, one entry per job that GitHub starts.

    A strategy that is more than one plain list (an ``include:``, a second axis) starts other jobs, so it is refused.
    """
    started: list[tuple[str, dict[str, int]]] = []
    for job in sorted(WINDOWS_RUNNER_JOBS):
        block = re.split(r"(?m)^  (?=[A-Za-z0-9_-]+:$)", workflow_text[workflow_text.index(f"\n  {job}:\n") + 1 :])[1]
        if not re.search(r"(?m)^    [\"']?strategy\b", block):
            started.append((job, {}))
            continue
        axis = re.fullmatch(r"strategy:\nfail-fast: false\nmatrix:\n(\w+): \[([0-9, ]+)\]", "\n".join(_strategy_block(block)))
        if not axis:
            raise AssertionError(f"{job}: its strategy is not one plain list of numbers")
        started += [(job, {axis[1]: int(n)}) for n in axis[2].split(",")]
    return started


def workflow_runners(workflow_text: str) -> dict[str, list[str]]:
    """Every job id with the values of its job-level ``runs-on`` keys, as written (no key gives ``[]``)."""
    workflow = workflow_text.replace("\r\n", "\n")
    lines = workflow[workflow.index("\njobs:\n") + len("\njobs:\n") :].split("\n")
    runners: dict[str, list[str]] = {}
    current = ""
    for line in lines:
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        indent = len(line) - len(line.lstrip(" "))
        if indent == 2:
            current = line.strip().split(":", 1)[0].strip("\"' ")
            runners.setdefault(current, [])
        elif indent == 4:
            found = re.match(r"""["']?runs-on["']?\s*:\s*(.*?)\s*$""", line.strip())
            if found:
                runners[current].append(found.group(1))
    return runners


def windows_runner_problems(workflow_text: str) -> list[str]:
    """Why the runner of a tests.yml job is not the pinned one: WINDOWS_RUNS_ON for the nine Windows jobs, ubuntu-latest for every other."""
    runners = workflow_runners(workflow_text)
    problems = [f"{job}: this Windows job is missing" for job in sorted(WINDOWS_RUNNER_JOBS - set(runners))]
    for job, values in runners.items():
        want = WINDOWS_RUNS_ON.get(job, "ubuntu-latest")
        if values != [want]:
            problems.append(f"{job}: runs-on is {values}, not {[want]}")
    return problems


def evaluate_runs_on(value: str, event: str, variables: dict[str, str], matrix: dict[str, int]):
    """GitHub's result for a runs-on scalar: a plain label, or a ``${{ }}`` with the operators and names the selector uses.

    ``&&`` and ``||`` return an operand and stop early, strings compare without regard to case, an unset
    variable reads as an empty string, and an array is true even when it is empty. A matrix value and a number
    compare as numbers; a matrix value the job does not have is an error here.
    """
    if re.fullmatch(r"[\w-]+", value):
        return value
    source = value.strip().removeprefix("${{").removesuffix("}}").strip()
    tokens = re.findall(r"'(?:[^']|'')*'|==|!=|&&|\|\||[()]|[A-Za-z_][\w.-]*|\d+", source)
    if "".join(tokens) != re.sub(r"\s+(?=(?:[^']*'[^']*')*[^']*$)", "", source):
        raise ValueError(f"not an expression this reader knows: {source}")
    at = 0

    def take(expected: str | None = None) -> str:
        nonlocal at
        token = tokens[at]
        if expected is not None and token != expected:
            raise ValueError(f"expected {expected}, got {token}")
        at += 1
        return token

    def primary():
        token = take()
        if token.startswith("'"):
            return lambda: token[1:-1].replace("''", "'")
        if token == "fromJSON":
            take("(")
            inner = either()
            take(")")
            return lambda: json.loads(inner())
        if token == "github.event_name":
            return lambda: event
        if token.startswith("vars."):
            return lambda: variables.get(token.removeprefix("vars."), "")
        if token.startswith("matrix."):
            return lambda: matrix[token.removeprefix("matrix.")]
        if token.isdigit():
            return lambda: int(token)
        raise ValueError(f"unknown name {token}")

    def same(left, right) -> bool:
        if type(left) is not type(right):
            raise ValueError(f"this reader does not compare {left!r} with {right!r}")
        return left.casefold() == right.casefold() if isinstance(left, str) else left == right

    def comparison():
        left = primary()
        if at < len(tokens) and tokens[at] in ("==", "!="):
            operator, right = take(), primary()
            return lambda: same(left(), right()) is (operator == "==")
        return left

    def chain(operator: str, operand, stop_on: bool):
        terms = [operand()]
        while at < len(tokens) and tokens[at] == operator:
            take()
            terms.append(operand())

        def run():
            result = None
            for term in terms:
                result = term()
                if (isinstance(result, (list, dict)) or bool(result)) is stop_on:
                    break
            return result

        return run

    def both():
        return chain("&&", comparison, False)

    def either():
        return chain("||", both, True)

    program = either()
    if at != len(tokens):
        raise ValueError(f"unread tokens: {tokens[at:]}")
    return program()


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
# CI-MQ-SELF-HOSTED-RUNNERS-1 r6: the nine build variables are read by qmake and make only, never by the guard step's
# shell; test_hosted_windows_skips.BUILD_VALUES pins their values.
ALLOWED_GUARD_JOB_ENV = {
    "QT_VERSION", "QT_OUTPUT_DIR", "MAKEFLAGS", "GNUMAKEFLAGS", "MAKEFILES", "MAKE",
    "QMAKEFLAGS", "QMAKEFEATURES", "QMAKEPATH", "QMAKESPEC", "XQMAKESPEC",
}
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


class WindowsRunnerSelectorTests(unittest.TestCase):
    """CI-MQ-SELF-HOSTED-RUNNERS-1 r3: which runner each job of tests.yml can reach, for every switch value and event."""

    # `on` in any letter case is the contract, not an accident (r4): GitHub compares strings without case.
    # The last six rows are the values of the r2 reviews: a bare word failed to parse, `[]` passed an empty
    # label list, and the arrays and the quoted label sent Windows jobs to any runner they named.
    SWITCH_VALUES = (
        (None, False), ("", False), ("on", True), ("ON", True), ("off", False), ("true", False), ("on ", False), (" ", False),
        ("windows", False), ("[]", False), ('["self-hosted"]', False), ('["self-hosted","Windows","X64","mlv-win-fast"]', False),
        ('"ubuntu-latest"', False), ("null", False),
    )

    def setUp(self) -> None:
        self.workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")

    def test_the_switch_moves_only_the_listed_jobs_whatever_its_value(self) -> None:
        # r6: each of the 47 Windows jobs that GitHub starts, not only each job id. A job outside the list never gets the
        # self-hosted labels. A new oracle part is outside the list until it has a measured time.
        runners = workflow_runners(self.workflow)
        started = windows_matrix(self.workflow)
        self.assertEqual(len(started), 47)
        moved = set()
        for job, matrix in started:
            for event in ("merge_group", "pull_request", "workflow_dispatch"):
                for value, switched_on in self.SWITCH_VALUES:
                    with self.subTest(job=job, matrix=matrix, event=event, value=value):
                        # Both names: the row is about what a value of the workflow's own variable can do.
                        variables = {} if value is None else {"CI_MQ_SELF_HOSTED": value, "CI_RUNS_ON": value}
                        listed = job == SELF_HOSTED_JOB and matrix["part"] in SELF_HOSTED_PART_SECONDS
                        want = SELF_HOSTED_LABELS if listed and switched_on and event == "merge_group" else "windows-latest"
                        got = evaluate_runs_on(runners[job][0], event, variables, matrix)
                        if got != "windows-latest":
                            moved.add((job, *matrix.values()))
                        self.assertEqual(got, want, "contract: `on` in any letter case moves the listed jobs of a merge_group run, and nothing else")
        self.assertEqual(moved, {(SELF_HOSTED_JOB, part) for part in SELF_HOSTED_PART_SECONDS})
        # A ninth part that the list of parts does not show (review of 2c04ecf7, A4).
        parts = "        part: [1, 2, 3, 4, 5, 6, 7, 8]\n"
        self.assertEqual(self.workflow.count(parts), 1)
        for extra in ("        include: [{part: 9}]\n", "        again: [1, 2]\n"):
            with self.subTest(beside_the_parts=extra), self.assertRaisesRegex(AssertionError, SELF_HOSTED_JOB):
                windows_matrix(self.workflow.replace(parts, parts + extra))

    def test_the_listed_jobs_fit_on_three_runners_in_45_minutes_in_any_order(self) -> None:
        seconds = SELF_HOSTED_PART_SECONDS.values()
        # The last job to end starts when every runner is busy, so at the latest after a third of all the other work.
        latest_end = max((sum(seconds) - last) / SELF_HOSTED_RUNNERS + last for last in seconds)
        self.assertLessEqual(latest_end, SELF_HOSTED_LIMIT_SECONDS)
        slowest_order = 0
        for order in itertools.permutations(seconds):
            free = [0] * SELF_HOSTED_RUNNERS
            for job in order:
                free[free.index(min(free))] += job
            slowest_order = max(slowest_order, max(free))
        self.assertLessEqual(slowest_order, latest_end)

    def test_every_windows_job_carries_its_pinned_runner_and_every_other_job_is_ubuntu(self) -> None:
        self.assertEqual(windows_runner_problems(self.workflow), [])
        self.assertEqual(len(WINDOWS_RUNNER_JOBS), 9)
        self.assertEqual(self.workflow.count(f"\n    runs-on: {SELF_HOSTED_SELECTOR}\n"), 1)
        self.assertEqual(self.workflow.count("\n    runs-on: windows-latest\n"), 8)

    def test_a_changed_or_added_windows_runner_is_refused(self) -> None:
        selector, hosted = f"    runs-on: {SELF_HOSTED_SELECTOR}\n", "    runs-on: windows-latest\n"
        for job in sorted(WINDOWS_RUNNER_JOBS):
            start = self.workflow.index(f"\n  {job}:\n")
            line = f"    runs-on: {WINDOWS_RUNS_ON[job]}\n"
            at = self.workflow.index(line, start)
            for label, changed in (
                ("hosted where the selector belongs, or the other way round", selector if line == hosted else hosted),
                ("the selector for every part", selector.replace(" && matrix.part != 1", "")),
                ("the selector for other parts", selector.replace("!= 1", "!= 2")),
                ("another event", selector.replace("'merge_group'", "'pull_request'")),
                ("hard-coded self-hosted", "    runs-on: [self-hosted, Windows, X64, mlv-win-fast]\n"),
                ("labels from the variable", selector.replace("fromJSON('[\"self-hosted\",\"Windows\",\"X64\",\"mlv-win-fast\"]')", "fromJSON(vars.CI_RUNS_ON)")),
                ("block list", "    runs-on:\n      - self-hosted\n"),
                ("quoted key twice", line + "    \"runs-on\": windows-latest\n"),
            ):
                with self.subTest(job=job, mutant=label):
                    mutated = self.workflow[:at] + changed + self.workflow[at + len(line) :]
                    problems = windows_runner_problems(mutated)
                    self.assertTrue(len(problems) == 1 and problems[0].startswith(f"{job}: "), problems)
        for label, job, extra in (
            ("tenth hosted Windows job", "extra-windows", "    runs-on: windows-latest\n"),
            ("tenth job with the selector", "extra-windows", selector),
            ("tenth job, self-hosted", "Extra_Job", "    runs-on: self-hosted\n"),
            ("job with a matrix runner", "extra-matrix", "    runs-on: ${{ matrix.os }}\n"),
            ("job that calls a workflow", "extra-call", "    uses: ./.github/workflows/Windows.yml\n"),
        ):
            with self.subTest(mutant=label):
                problems = windows_runner_problems(self.workflow.rstrip("\n") + f"\n\n  {job}:\n{extra}")
                self.assertTrue(len(problems) == 1 and problems[0].startswith(f"{job}: "), problems)
        gate = self.workflow.index("\n  windows-dispatch-order:\n")
        at = self.workflow.index("    runs-on: ubuntu-latest\n", gate)
        moved = self.workflow[:at] + "    runs-on: windows-2022\n" + self.workflow[at + len("    runs-on: ubuntu-latest\n") :]
        self.assertEqual([p.split(":")[0] for p in windows_runner_problems(moved)], ["windows-dispatch-order"])


# CI-MQ-SELF-HOSTED-PYTHON-SETUP-1: the two halves of the Python setup in the nine Windows jobs. The hosted ones keep
# both, so that a changed runs-on alone brings one back to our own runners.
# The first is the step every other job has, less its `if:`; the second never runs an installer.
SETUP_PYTHON_BODY = (
    "        uses: actions/setup-python@ece7cb06caefa5fff74198d8649806c4678c61a1 # v6\n"
    "        with:\n"
    '          python-version-file: ".python-version"\n'
)
HOSTED_PYTHON_STEP = "      - name: Set up Python\n        if: runner.environment == 'github-hosted'\n" + SETUP_PYTHON_BODY
GUARDED_PWSH = (
    "        shell: pwsh -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "
    "\"$ErrorActionPreference = 'Stop'; $PSNativeCommandUseErrorActionPreference = $true; . '{0}'\"\n"
)
SELF_HOSTED_PYTHON_STEP = (
    "      - name: Set up Python without an installer (self-hosted)\n"
    "        if: runner.environment == 'self-hosted'\n" + GUARDED_PWSH
    + "        run: '& tools/dependencies/install-portable-tool.ps1 -Tool python'\n"
)
COMPILER_STEP = (
    "      - name: Put a C compiler on PATH (self-hosted)\n"
    "        if: runner.environment == 'self-hosted' && matrix.shard <= 7\n" + GUARDED_PWSH
    + "        run: '& tools/dependencies/install-portable-tool.ps1 -Tool mingw'\n"
)


def python_setup_problems(workflow_text: str) -> list[str]:
    """Where a job's Python setup is not the one it needs: split in the nine Windows jobs and in any other that can move, plain elsewhere."""
    workflow = re.sub(r"(?m)^[ \t]*#.*\n", "", workflow_text.replace("\r\n", "\n"))
    problems: list[str] = []
    for block in re.split(r"(?m)^  (?=[A-Za-z0-9_-]+:$)", workflow[workflow.index("\njobs:\n") :])[1:]:
        job = block.split(":", 1)[0]
        uses, portable = block.count("actions/setup-python@"), block.count("install-portable-tool.ps1 -Tool python")
        if job in WINDOWS_RUNNER_JOBS or "self-hosted" in " ".join(workflow_runners("\njobs:\n  " + block)[job]) or "vars.CI_MQ_SELF_HOSTED" in block:
            split = HOSTED_PYTHON_STEP + "\n" + SELF_HOSTED_PYTHON_STEP
            if (uses, portable, block.count(split)) != (1, 1, 1):
                problems.append(f"{job}: is a Windows job or can run on our own runner, and does not carry the split Python setup once")
            # Python with an argument or inside brackets, or as all that a `run:` or a line of its block holds.
            elif re.search(
                r"(?im)(?<![\w.-])py(?:thon)?3?(?:\.exe)?['\"]?(?:[ \t]+\S|\))"
                r"|^[ \t]*(?:-[ \t]+)?(?:run:)?[ \t'\"&]*py(?:thon)?3?(?:\.exe)?['\"]*[ \t]*$",
                block[block.index("\n    steps:\n") : block.index(split)],
            ):
                problems.append(f"{job}: calls python before the setup")
        elif portable or uses != block.count("      - name: Set up Python\n" + SETUP_PYTHON_BODY):
            problems.append(f"{job}: a hosted job does not carry the plain Python setup")
    return problems


class PythonSetupStepTests(unittest.TestCase):
    """CI-MQ-SELF-HOSTED-PYTHON-SETUP-1: which Python setup each job of tests.yml carries."""

    def setUp(self) -> None:
        self.workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")

    def test_every_windows_job_splits_the_python_setup(self) -> None:
        self.assertEqual(python_setup_problems(self.workflow), [])
        self.assertEqual(self.workflow.count(HOSTED_PYTHON_STEP + "\n" + SELF_HOSTED_PYTHON_STEP), len(WINDOWS_RUNNER_JOBS))
        self.assertEqual(self.workflow.count("      - name: Set up Python\n" + SETUP_PYTHON_BODY), 2)

    def test_a_job_without_the_split_setup_is_refused(self) -> None:
        plain = "      - name: Set up Python\n" + SETUP_PYTHON_BODY
        for job in sorted(WINDOWS_RUNNER_JOBS):
            start = self.workflow.index(f"\n  {job}:\n")
            for label, old, new in (
                ("hosted step without its condition", HOSTED_PYTHON_STEP, plain),
                ("no hosted step", HOSTED_PYTHON_STEP + "\n", ""),
                ("no self-hosted step", SELF_HOSTED_PYTHON_STEP, ""),
                ("self-hosted step never runs", "if: runner.environment == 'self-hosted'\n", "if: false\n"),
                *(
                    (f"before the setup: {call}", HOSTED_PYTHON_STEP, f"      - run: {call}\n\n" + HOSTED_PYTHON_STEP)
                    for call in (
                        "python -V", "PYTHON.EXE -V", "py -3 -V", "python\t-V", "\"& 'python.exe' -V\"",
                        "'& (Get-Command python) -V'", "\"& (Get-Command 'py.exe').Source -V\"",
                        "python", "python.exe", "py", "py.exe", "|\n          python",
                    )
                ),
            ):
                with self.subTest(job=job, mutant=label):
                    at = self.workflow.index(old, start)
                    problems = python_setup_problems(self.workflow[:at] + new + self.workflow[at + len(old) :])
                    self.assertEqual([p.split(":")[0] for p in problems], [job])
        for label, runs_on in (("selector", SELF_HOSTED_SELECTOR),("labels", "[self-hosted, Windows]")):
            with self.subTest(added_job=label):
                added = f"\n  extra-windows:\n    runs-on: {runs_on}\n    steps:\n{plain}"
                self.assertEqual([p.split(":")[0] for p in python_setup_problems(self.workflow + added)], ["extra-windows"])

    def test_the_shards_that_compile_c_get_a_compiler_on_our_own_runner(self) -> None:
        shard = self.workflow[self.workflow.index("\n  repo-hygiene-python-windows-shard:\n") :]
        self.assertLess(shard.index(COMPILER_STEP), shard.index("      - name: Run repo hygiene unittest shard"))
        self.assertEqual(self.workflow.count("install-portable-tool.ps1 -Tool mingw"), 1)
        # Only light shards get it, so the class that fails in CI without gcc must stay out of the heavy parts.
        heavy = (ROOT / "tools/repo_hygiene/ci_unittest_heavy_set.json").read_text(encoding="utf-8")
        self.assertNotIn("test_raw_uint16_per_frame_keys", heavy)


@unittest.skipUnless(sys.platform == "win32", "the script runs in the Windows jobs only")
class PortableToolScriptTests(unittest.TestCase):
    """CI-MQ-SELF-HOSTED-PYTHON-SETUP-1: the real script in a scratch tree, on an archive made from the running Python."""

    VERSION = ".".join(map(str, sys.version_info[:3]))

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="portable tool ", ignore_cleanup_errors=True)
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        self.tools = self.root / "repo" / "tools" / "dependencies"
        self.tools.mkdir(parents=True)
        for name in ("install-portable-tool.ps1", "portable_py_launcher.py"):
            shutil.copyfile(ROOT / "tools" / "dependencies" / name, self.tools / name)
        self.runner_temp = self.root / "temp"
        self.runner_temp.mkdir()

    def make_archive(self, pip: bool = False) -> Path:
        """The running Python without its site-packages; with ``pip`` also a stand-in pip that holds pip's real launcher stub."""
        base = Path(sys.base_prefix)
        archive = self.root / "python.zip"
        library = [f for f in (base / "Lib").rglob("*.py") if not {"site-packages", "test", "idlelib"} & set(f.relative_to(base).parts)]
        with zipfile.ZipFile(archive, "w") as target:
            for file in [base / "python.exe", *base.glob("*.dll"), *(base / "DLLs").glob("*.pyd"), *library]:
                target.write(file, f"tools/{file.relative_to(base).as_posix()}")
            if pip:
                import pip as real_pip

                stub = Path(real_pip.__file__).parent / "_vendor" / "distlib" / "t64.exe"
                target.write(stub, "tools/Lib/site-packages/pip/_vendor/distlib/t64.exe")
                target.writestr("tools/Lib/site-packages/pip/__init__.py", "")
                target.writestr("tools/Lib/site-packages/pip/__main__.py", "import pip\nprint('pip 0 from', pip.__path__[0])\n")
        return archive

    def run_script(self, archive: Path, *, sha256: str | None = None, pin: str | None = None, wanted: str | None = None, url: object = ..., tool: str = "python", folder: object = "tools", **environ: str):
        pinned = {"version": pin or self.VERSION, "url": archive.as_uri() if url is ... else url, "folder": folder,
                  "sha256": hashlib.sha256(archive.read_bytes()).hexdigest() if sha256 is None else sha256}
        (self.tools / "portable-tools.json").write_text(json.dumps({tool: pinned}), encoding="utf-8")
        (self.root / "repo" / ".python-version").write_text((wanted or pinned["version"]) + "\n", encoding="utf-8")
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("PYTHON", "PIP_"))}
        env |= {"RUNNER_TEMP": str(self.runner_temp), "GITHUB_PATH": str(self.root / "path"), "GITHUB_ENV": str(self.root / "env"), **environ}
        return subprocess.run(
            ["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(self.tools / "install-portable-tool.ps1"), "-Tool", tool],
            cwd=self.root / "repo", env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
        )

    def test_each_wrong_archive_is_refused_by_name_and_nothing_reaches_the_path(self) -> None:
        archive = self.make_archive()
        for label, code, options in (
            ("wrong hash", "PORTABLE_TOOL_HASH", {"sha256": "0" * 64}),
            ("no hash", "PORTABLE_TOOL_PIN", {"sha256": ""}),
            ("upper-case text that is no digest", "PORTABLE_TOOL_PIN", {"sha256": "X" * 64}),
            ("another version in the archive", "PORTABLE_PYTHON_VERSION", {"pin": "3.1.4"}),
            ("another folder in the archive", "PORTABLE_TOOL_ERROR", {"folder": "elsewhere"}),
            (".python-version moved, pin did not", "PORTABLE_TOOL_PIN", {"wanted": "3.1.4"}),
            ("no pip", "PORTABLE_PYTHON_PIP", {}),
            ("no RUNNER_TEMP", "PORTABLE_TOOL_ENV", {"RUNNER_TEMP": ""}),
            ("a list where the hash belongs", "PORTABLE_TOOL_PIN", {"sha256": []}),
            ("a folder that PATH would split", "PORTABLE_TOOL_ENV", {"RUNNER_TEMP": str(self.root / "a;b")}),
            ("a folder that a cp1252 pipe cannot carry", "PORTABLE_TOOL_ENV", {"RUNNER_TEMP": str(self.root / "\u6784\u5efa")}),
            ("a version that is no text", "PORTABLE_TOOL_PIN", {"pin": True, "wanted": self.VERSION}),
            ("RUNNER_TEMP is a file", "PORTABLE_TOOL_ERROR", {"RUNNER_TEMP": str(archive)}),
            ("a list of four addresses", "PORTABLE_TOOL_PIN", {"url": [archive.as_uri()] * 4}),
            ("an empty list of addresses", "PORTABLE_TOOL_PIN", {"url": []}),
            ("no address", "PORTABLE_TOOL_PIN", {"url": None}),
            ("a number where the address belongs", "PORTABLE_TOOL_PIN", {"url": 7}),
            ("one text that curl reads as two addresses", "PORTABLE_TOOL_PIN", {"url": archive.as_uri().replace("python.zip", "{python.zip,python.zip}")}),
            ("an option of curl where the address belongs", "PORTABLE_TOOL_PIN", {"url": "-V"}),
        ):
            with self.subTest(case=label):
                done = self.run_script(archive, **options)
                self.assertNotEqual(done.returncode, 0, done.stdout)
                self.assertIn(code + ":", re.sub(r"\x1b\[[0-9;]*m", "", done.stderr), done.stdout)
                self.assertFalse((self.root / "path").exists() or (self.root / "env").exists())

    def test_a_good_archive_gives_a_new_folder_with_python_pip_and_py(self) -> None:
        left_behind = self.runner_temp / "portable-python-000000000000" / "tools"
        left_behind.mkdir(parents=True)
        (left_behind / "python.exe").write_bytes(b"left by an earlier job")
        done = self.run_script(self.make_archive(pip=True))
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        scripts, folder = (self.root / "path").read_text(encoding="utf-8").splitlines()
        self.assertEqual(Path(scripts), Path(folder) / "Scripts")
        self.assertTrue(Path(scripts).is_dir())
        self.assertEqual(Path(folder).parents[1], self.runner_temp)
        self.assertNotEqual(Path(folder), left_behind)
        self.assertEqual((self.root / "env").read_text(encoding="utf-8"), "PYTHONNOUSERSITE=1\nPIP_CONFIG_FILE=nul\n")
        py =str(Path(folder) / "py.exe")
        program = "import sys; print(sys.prefix, sys.argv[1:], sys.stdin.read()); sys.exit(7)"
        arguments = ["a b", 'q"x', "tail\\"]
        for selector in ([], ["-3"], [f"-3.{sys.version_info.minor}"]):
            with self.subTest(selector=selector):
                ran = subprocess.run([py, *selector, "-c", program, *arguments], input="in", capture_output=True, text=True, timeout=60)
                self.assertEqual((ran.returncode, ran.stdout), (7, f"{folder} {arguments} in\n"), ran.stderr)
        # Windows looks beside the calling program before its own folders, so a bare `py` of this Python never reaches a
        # C:\Windows\py.exe. Shown with the name of a program that every Windows has in System32.
        shutil.copyfile(py, Path(folder) / "hostname.exe")
        system_only = {**os.environ, "PATH": str(Path(os.environ["SystemRoot"]) / "System32")}
        for name in ("py", "hostname"):
            with self.subTest(bare_name=name):
                nested = f"import subprocess; subprocess.run(['{name}', '-3', '-c', 'import sys; print(sys.prefix)'], check=True)"
                ran = subprocess.run([str(Path(folder) / "python.exe"), "-c", nested], env=system_only, capture_output=True, text=True, timeout=60)
                self.assertEqual((ran.returncode, ran.stdout.strip()), (0, folder), ran.stderr)
        for selector in ("-2", "-3.1", "-V:3.1", "--list"):
            with self.subTest(selector=selector):
                self.assertEqual(subprocess.run([py, selector, "-c", "pass"], capture_output=True, timeout=60).returncode, 103)

    def test_python_and_pip_settings_of_the_machine_stop_at_this_step(self) -> None:
        archive = self.make_archive(pip=True)
        for name, value in (("PIP_USER", "1"), ("PYTHONIOENCODING", "utf-16-le"), ("PYTHONHOME", sys.base_prefix), ("PIP_CONFIG_FILE", "machine.ini"), ("__PYVENV_LAUNCHER__", "C:\\absent\\Scripts\\python.exe")):
            with self.subTest(variable=name):
                (self.root / "env").unlink(missing_ok=True)
                done = self.run_script(archive, **{name: value})
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                # Later steps get it empty, which Python and pip read as not set.
                self.assertEqual((self.root / "env").read_text(encoding="utf-8"), f"{name}=\nPYTHONNOUSERSITE=1\nPIP_CONFIG_FILE=nul\n")
        python = str(Path((self.root / "path").read_text(encoding="utf-8").splitlines()[-1]) / "python.exe")
        ran = subprocess.run([python, "-c", "import sys; print(sys.executable)"], env={**os.environ, "__PYVENV_LAUNCHER__": ""}, capture_output=True, text=True, timeout=60)
        self.assertEqual(ran.stdout.strip(), python, ran.stderr)

    def test_the_tool_is_published_whole_or_not_at_all(self) -> None:
        import msvcrt

        archive = self.make_archive(pip=True)
        for blocked, other in (("GITHUB_PATH", "env"), ("GITHUB_ENV", "path")):
            with self.subTest(cannot_be_written=blocked):
                done = self.run_script(archive, **{blocked: str(self.runner_temp)})
                self.assertNotEqual(done.returncode, 0, done.stdout)
                self.assertIn("PORTABLE_TOOL_ERROR:", re.sub(r"\x1b\[[0-9;]*m", "", done.stderr))
                left = self.root / other
                self.assertEqual(left.read_bytes() if left.exists() else b"", b"")
        # A file that opens and then cannot be written, like one on a full disk: both files keep what earlier steps wrote and
        # get nothing of this one, whichever of the two fails (review of 2c04ecf7, A2: the settings stayed). The lock begins
        # behind the old content, so it stops the write and not the look at the last byte.
        for ending in (b"\n", b"", b"\r"):
            earlier = {"env": b"EARLIER=1" + ending, "path": b"C:\\earlier" + ending}
            for locked in earlier:
                with self.subTest(opens_and_cannot_be_written=locked, last_line_ends_with=ending):
                    for name, content in earlier.items():
                        (self.root / name).write_bytes(content)
                    with open(self.root / locked, "rb") as held:
                        held.seek(len(earlier[locked]))
                        msvcrt.locking(held.fileno(), msvcrt.LK_NBLCK, 4096)
                        done = self.run_script(archive)
                        held.seek(len(earlier[locked]))
                        msvcrt.locking(held.fileno(), msvcrt.LK_UNLCK, 4096)
                    self.assertNotEqual(done.returncode, 0, done.stdout)
                    self.assertIn("PORTABLE_TOOL_ERROR:", re.sub(r"\x1b\[[0-9;]*m", "", done.stderr))
                    self.assertEqual({name: (self.root / name).read_bytes() for name in earlier}, earlier)
            # Each record is a line of its own, also behind a last line without an end (sol on 5df14619), and a file that
            # ends well gets no empty line. The runner ends a setting at LF or CR LF, so a CR alone belongs to the old value
            # and stays in it only when CR LF follows (review of 3998c877, A2).
            with self.subTest("a good run adds to what earlier steps wrote", last_line_ends_with=ending):
                for name, content in earlier.items():
                    (self.root / name).write_bytes(content)
                done = self.run_script(archive)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                for name, added in (
                    ("env", rb"PYTHONNOUSERSITE=1\nPIP_CONFIG_FILE=nul\n"),
                    ("path", rb"[^\r\n]+\\tools\\Scripts\n[^\r\n]+\\tools\n"),
                ):
                    with self.subTest(file=name):
                        old = re.escape(earlier[name] + (b"" if ending == b"\n" else b"\r\n"))
                        self.assertRegex((self.root / name).read_bytes(), rb"\A" + old + added + rb"\Z")

    def test_a_python_that_also_reads_another_folder_is_refused(self) -> None:
        # The registry of the machine can add folders to sys.path; a .pth file does the same without touching the registry.
        archive = self.make_archive(pip=True)
        with zipfile.ZipFile(archive, "a") as target:
            target.writestr("tools/Lib/site-packages/elsewhere.pth", f"{self.runner_temp}\n")
        done = self.run_script(archive)
        self.assertNotEqual(done.returncode, 0, done.stdout)
        self.assertIn("PORTABLE_PYTHON_FOLDER:", re.sub(r"\x1b\[[0-9;]*m", "", done.stderr))
        self.assertFalse((self.root / "path").exists())

    def make_gcc(self, code: str) -> bytes:
        """A gcc.exe that runs ``code``: pip's launcher stub with a program behind it."""
        import pip as real_pip

        program = io.BytesIO()
        with zipfile.ZipFile(program, "w") as target:
            target.writestr("__main__.py", code)
        stub = (Path(real_pip.__file__).parent / "_vendor" / "distlib" / "t64.exe").read_bytes()
        return stub + f'#!"{sys.executable}" -I\n'.encode() + program.getvalue()

    def make_older_gcc(self) -> tuple[Path, Path]:
        """The mingw64 folder of an earlier extraction, whose gcc.exe reports 13.1.0, and the file it writes when it runs."""
        folder, ran = self.runner_temp / "portable-mingw-000000000000" / "mingw64", self.root / "older-gcc-ran"
        (folder / "bin").mkdir(parents=True)
        (folder / "bin" / "gcc.exe").write_bytes(self.make_gcc(f"open({str(ran)!r}, 'w').close()\nprint('13.1.0')\n"))
        return folder, ran

    def test_a_compiler_package_must_hold_what_its_pin_says(self) -> None:
        # The digest is right in every row, so only what the script measures after unpacking can refuse.
        archive = self.root / "mingw.zip"
        for label, reports, exit_code, folder, refusal in (
            ("another version", "12.2.0", 0, "mingw64", "PORTABLE_MINGW_VERSION: gcc reports '12.2.0', not 13.1.0"),
            ("the pinned version and an error", "13.1.0", 1, "mingw64", "PORTABLE_MINGW_VERSION: gcc reports '13.1.0', not 13.1.0"),
            ("another folder", "13.1.0", 0, "elsewhere", "PORTABLE_TOOL_ERROR:"),
            ("the pinned version", "13.1.0", 0, "mingw64", None),
        ):
            with self.subTest(package=label):
                for name in ("path", "env"):
                    (self.root / name).unlink(missing_ok=True)
                with zipfile.ZipFile(archive, "w") as target:
                    answer = f"print({reports!r} if sys.argv[1:] == ['-dumpfullversion'] else sys.argv)"
                    target.writestr("mingw64/bin/gcc.exe", self.make_gcc(f"import sys\n{answer}\nsys.exit({exit_code})\n"))
                done = self.run_script(archive, tool="mingw", folder=folder, pin="13.1.0")
                if refusal:
                    self.assertNotEqual(done.returncode, 0, done.stdout)
                    self.assertIn(refusal, re.sub(r"\x1b\[[0-9;]*m", "", done.stderr))
                    self.assertFalse((self.root / "path").exists() or (self.root / "env").exists())
                else:
                    self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                    bin_folder = Path((self.root / "path").read_text(encoding="utf-8").rstrip("\n"))
                    self.assertEqual((bin_folder.parts[-2:], bin_folder.parents[2]), (("mingw64", "bin"), self.runner_temp))
                    self.assertTrue((bin_folder / "gcc.exe").is_file())
                    self.assertEqual((self.root / "env").read_text(encoding="utf-8"), "")

    def test_a_folder_outside_the_new_extraction_is_refused_before_any_probe(self) -> None:
        older_gcc, ran = self.make_older_gcc()
        fresh = self.root / "mingw.zip"
        with zipfile.ZipFile(fresh, "w") as target:
            target.writestr("mingw64/bin/readme.txt", "no compiler")
        python = self.make_archive(pip=True)
        with zipfile.ZipFile(python) as source:
            source.extractall(self.runner_temp / "portable-python-000000000000")
        before = sorted(self.runner_temp.iterdir())
        for tool, archive, folder in (
            ("mingw", fresh, "..\\portable-mingw-000000000000\\mingw64"),
            ("mingw", fresh, "mingw64/../../portable-mingw-000000000000/mingw64"),
            ("mingw", fresh, str(older_gcc)),
            ("mingw", fresh, ".."),
            ("mingw", fresh, ""),
            ("mingw", fresh, ["mingw64"]),
            ("python", python, ["tools"]),
            ("python", python, "..\\portable-python-000000000000\\tools"),
            ("python", python, str(self.runner_temp / "portable-python-000000000000" / "tools")),
        ):
            with self.subTest(tool=tool, folder=folder):
                done = self.run_script(archive, tool=tool, folder=folder, **({"pin": "13.1.0"} if tool == "mingw" else {}))
                self.assertNotEqual(done.returncode, 0, done.stdout)
                self.assertIn("PORTABLE_TOOL_FOLDER:", re.sub(r"\x1b\[[0-9;]*m", "", done.stderr))
                self.assertFalse(ran.exists() or (self.root / "path").exists() or (self.root / "env").exists())
                self.assertEqual(sorted(self.runner_temp.iterdir()), before, "refused before the download")

    def test_a_link_in_the_archive_cannot_lead_to_an_older_folder(self) -> None:
        older_gcc, ran = self.make_older_gcc()
        archive = self.root / "link.zip"
        link = zipfile.ZipInfo("mingw64")
        link.create_system, link.external_attr = 3, 0o120777 << 16
        with zipfile.ZipFile(archive, "w") as target:
            target.writestr(link, older_gcc.as_posix())
        done = self.run_script(archive, tool="mingw", folder="mingw64", pin="13.1.0")
        self.assertNotEqual(done.returncode, 0, done.stdout)
        # An account without the right to make a link already fails to unpack it.
        self.assertRegex(re.sub(r"\x1b\[[0-9;]*m", "", done.stderr), "PORTABLE_TOOL_(FOLDER|UNPACK):")
        self.assertFalse(ran.exists() or (self.root / "path").exists())

    def test_a_server_cannot_stretch_the_download(self) -> None:
        # The real curl against a local server, with short times: 3 attempts of 2 s and waits of 1 s.
        requests: list[str] = []

        class Server(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                requests.append(self.path)
                if self.path == "/third-time" and len(requests) == 3:
                    self.send_response(200)
                    self.end_headers()
                    self.wfile.write(b"not the archive")
                elif self.path == "/stalls":
                    self.send_response(200)
                    self.send_header("Content-Length", "9")
                    self.end_headers()
                    self.wfile.flush()
                    released.wait(30)
                else:
                    self.send_response(404 if self.path == "/absent" else 503)
                    self.send_header("Retry-After", "20")
                    self.end_headers()

            def log_message(self, *arguments: object) -> None:
                pass

        released = threading.Event()
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Server)
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        self.addCleanup(released.set)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        script = self.tools / "install-portable-tool.ps1"
        text = script.read_text(encoding="utf-8")
        for old, new in (("'=https,file'", "'=http,file'"), ("[Math]::Min(180,", "[Math]::Min(2,"), ("in 0, 5, 15)", "in 0, 1, 1)")):
            text = text.replace(old, new)
        script.write_text(text, encoding="utf-8")
        archive = self.root / "archive.zip"
        archive.write_bytes(b"the archive")
        for path in ("/busy", "/absent", "/stalls", "/third-time"):
            code = "PORTABLE_TOOL_HASH" if path == "/third-time" else "PORTABLE_TOOL_DOWNLOAD"
            with self.subTest(server=path):
                requests.clear()
                start = time.monotonic()
                done = self.run_script(archive, tool="mingw", folder="mingw64", pin="13.1.0", url=f"http://127.0.0.1:{server.server_port}{path}")
                took = time.monotonic() - start
                self.assertIn(code + ":", re.sub(r"\x1b\[[0-9;]*m", "", done.stderr), done.stdout)
                self.assertFalse((self.root / "path").exists() or (self.root / "env").exists())
                self.assertEqual(requests, [path] * 3)
                # One obeyed Retry-After is 20 s; the script itself needs 8 s and the start of PowerShell.
                self.assertLess(took, 20)

    def test_the_download_ends_inside_its_total_limit(self) -> None:
        """Every timing input of the download, on a clock that nobody waits for: curl, Start-Sleep and Get-Uptime are stand-ins."""
        durations = sorted({*range(0, 401, 40), 1, 179, 180, 181, 3600})
        # A row: seconds the process stands still after the first look at the clock (the start of the limit), seconds it
        # stands still after ONE later look (each look of the run in its turn; 0 is no second stop), length of an attempt,
        # attempts that fail, Retry-After of the server, and how much longer than asked each wait lasts.
        busy = [(after, 0) for after in (60, 3600)] + [(0, late) for late in (0.01, 0.5, 10, 45, 200, 403.5, 404.25, 582, 600)]
        begins = (1, 408, 409, 410, 573, 574, 583, 584, 587, 588, 588.5, 588.75, 589, 590, 3600)
        rows = [(0, 0, duration, failures, 0, 0) for duration in durations for failures in range(4)]
        rows += [(0, 0, duration, failures, *slow) for duration in (0, 40, 180, 3600) for failures in range(4) for slow in busy]
        rows += [(begin, 0, duration, failures, 0, 0) for duration in (0, 1, 40, 180, 3600) for failures in range(4) for begin in begins]
        rows += [
            (begin, stop, duration, failures, 0, 0) for begin in (0, 573.75, 583.75, 588, 588.75) for stop in (0.25, 1.5, 6.5, 600)
            for duration, failures in ((0, 3), (0.5, 0), (0.5, 1), (180, 3))
        ]
        # The two inputs of the reviews of 497dd4ae and 666f86e8. Both are rows of the table above, pinned by name below.
        late_transfer, late_wait = (588.75, 1.5, 0.5, 0, 0, 0), (583.75, 6.5, 0, 3, 0, 0)
        driver = self.root / "sweep.ps1"
        driver.write_text(textwrap.dedent(r"""
            param($Script, $Rows, [int]$Part)
            # A transfer and a wait record the simulated clock at the moment they START. A start is late at 589 s or more:
            # the limit of the script in whole seconds seen (590 s real), so a look at that moment would already refuse.
            function Add-Start([string]$What) {
                if ($global:clock -ge 589) { $global:lateStarts += "$What@$($global:clock)@$($global:looks)" }
            }
            # Each wait and each transfer needs a look at the clock of its own, right before it, that saw time left.
            function Use-Look([string]$What, [double]$Given, [double]$Least, [double]$Most) {
                if ($null -eq $global:look) { $global:bad += "$What-without-a-look" }
                elseif ($global:look -ge 589) { $global:bad += "$What-past-the-limit" }
                elseif ($Given -lt $Least -or $Given -gt $Most) { $global:bad += "$What-of-$Given-s" }
                $global:look = $null
            }
            # One call of curl as its manual has it: --max-time cuts one attempt, and a wait between two attempts of
            # --retry is at least the Retry-After of the server.
            function Use-StandIn {
                $most = [double]::PositiveInfinity; $retries = 0
                for ($i = 0; $i -lt $args.Count; $i++) {
                    switch -CaseSensitive ($args[$i]) { '--max-time' { $most = $args[$i + 1] } '--retry' { $retries = $args[$i + 1] } '--output' { $file = $args[$i + 1] } }
                }
                $right = [Math]::Min(180, 589 - $global:seen)
                Add-Start 'transfer'
                Use-Look 'transfer' $most $right $right
                if ($most -le 0) { $most = [double]::PositiveInfinity }
                for ($try = 0; $true; $try++) {
                    $global:clock += [Math]::Min($duration, $most)
                    $global:calls++
                    if ($duration -le $most -and $global:calls -gt $failures) { [IO.File]::WriteAllText($file, 'x'); $global:LASTEXITCODE = 0; return }
                    if ($try -ge $retries) { $global:LASTEXITCODE = 22; return }
                    $global:clock += [Math]::Max([Math]::Pow(2, $try), $after)
                }
            }
            function Start-Sleep {
                param([double]$Seconds, [double]$Milliseconds)
                $asked = $Seconds + $Milliseconds / 1000
                if ($asked) { Add-Start 'wait'; Use-Look 'wait' $asked 0 0.25; $global:clock += $asked + $late }
            }
            # Like the real one it counts whole seconds, so it can be almost one behind. The process can stand still after it.
            function Get-Uptime {
                $global:looks++
                $global:look = $global:seen = [Math]::Floor($global:clock)
                if ($global:looks -eq 1) { $global:clock += $begin }
                if ($global:looks -eq $at) { $global:clock += $stop }
                [timespan]::FromSeconds(1000 + $global:seen)
            }
            Set-Alias -Name "$env:SystemRoot\System32\curl.exe" -Value Use-StandIn
            function Test-Point([int]$at) {
                $global:clock = 0; $global:calls = 0; $global:looks = 0; $global:bad = @(); $global:lateStarts = @()
                # A program that ran before the script ended well.
                $global:LASTEXITCODE = 0
                try { & $Script -Tool mingw; $end = 'none' } catch { $end = "$_".Split(':')[0] }
                $worked = $global:LASTEXITCODE -eq 0
                # It goes on to the hash only after a look that saw the transfer end in time, and it gives up only when all
                # three attempts failed or when the time for the next wait is not left.
                if ($end -ceq 'PORTABLE_TOOL_HASH') {
                    if (-not $worked -or -not $global:calls -or $null -eq $global:look -or $global:look -ge 589) { $global:bad += 'accepted-late' }
                } elseif ($end -cne 'PORTABLE_TOOL_DOWNLOAD') { $global:bad += 'wrong-end' }
                elseif ($worked -or $global:calls -lt 3) {
                    if ($global:seen -lt 589 - $(if ($worked) { 0 } else { (0, 5, 15)[$global:calls] })) { $global:bad += 'gave-up-early' }
                }
                $started = if ($global:lateStarts) { $global:lateStarts -join ';' } else { '-' }
                "$row $at $global:looks $global:clock $end $started $($global:bad | Select-Object -Unique)"
            }
            $row = 0
            foreach ($values in Get-Content -LiteralPath $Rows -Raw | ConvertFrom-Json) {
                $begin, $stop, $duration, $failures, $after, $late = $values
                if ($row % 4 -eq $Part) {
                    Test-Point 0
                    if ($stop) { foreach ($number in 1..$global:looks) { Test-Point $number } }
                }
                $row++
            }
        """), encoding="utf-8")
        (self.root / "rows.json").write_text(json.dumps(rows), encoding="utf-8")
        pin = {"version": "13.1.0", "url": "https://example.invalid/a", "folder": "mingw64", "sha256": "0" * 64}
        (self.tools / "portable-tools.json").write_text(json.dumps({"mingw": pin}), encoding="utf-8")

        def sweep(part: int) -> subprocess.CompletedProcess:
            return subprocess.run(
                ["pwsh", "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(driver),
                 str(self.tools / "install-portable-tool.ps1"), str(self.root / "rows.json"), str(part)],
                env={**os.environ, "RUNNER_TEMP": str(self.runner_temp), "GITHUB_PATH": str(self.root / "path"), "GITHUB_ENV": str(self.root / "env")},
                capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300,
            )

        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            parts = list(pool.map(sweep, range(4)))
        runs: dict[tuple, list] = {row: [] for row in rows}
        self.assertEqual(len(runs), len(rows), "a row stands there twice")
        for line in "".join(part.stdout for part in parts).splitlines():
            number, at, looks, clock, end, started, *bad = line.split()
            late = [] if started == "-" else [(what, float(when), int(look)) for what, when, look in (item.split("@") for item in started.split(";"))]
            runs[rows[int(number)]].append((int(at), int(looks), float(clock), end, late, bad))
        for row, points in runs.items():
            # The stop came after every look that the run without it makes.
            last = points[0][1] if points and row[1] else 0
            self.assertEqual([point[0] for point in points], list(range(last + 1)), f"{row}\n{[part.stderr[-2000:] for part in parts]}")
        # A process that stands still between a look and the next command cannot be kept from starting that command, so one
        # late start is possible. The clock never goes back: any start behind a late one would be late too and counted.
        late_points = [(row, at, clock, end, late) for row, points in runs.items() for at, _, clock, end, late, _ in points if late]

        def broken(rule) -> list[str]:
            return [f"{row}, stop after look {at}: {end} at {clock:g} s, late starts {late}" for row, at, clock, end, late in late_points if rule(at, end, late)][:5]

        with self.subTest("a: without a stop of the process nothing starts late"):
            self.assertEqual(broken(lambda at, end, late: not at), [])
        with self.subTest("b: one stop gives at most one late start, directly behind the look where the process stood"):
            self.assertEqual(broken(lambda at, end, late: at and (len(late) > 1 or late[0][2] != at)), [])
        with self.subTest("c: behind a late start come no other start and no hash"):
            self.assertEqual(broken(lambda at, end, late: len(late) > 1 or end != "PORTABLE_TOOL_DOWNLOAD"), [])
        with self.subTest("the sweep reaches a late transfer and a late wait"):
            self.assertEqual({what for *_, late in late_points for what, _, _ in late}, {"transfer", "wait"})
        with self.subTest("look at 588.75 s, curl starts at 590.25 s and ends with 0 at 590.75 s: refused"):
            self.assertEqual(runs[late_transfer][3][2:5], (590.75, "PORTABLE_TOOL_DOWNLOAD", [("transfer", 590.25, 3)]))
        with self.subTest("look at 583.75 s, a 250 ms wait starts at 590.25 s: refused at 590.50 s"):
            self.assertEqual(runs[late_wait][6][2:5], (590.5, "PORTABLE_TOOL_DOWNLOAD", [("wait", 590.25, 6)]))
        with self.subTest("a stop between the failed transfer and the wait: no wait follows"):
            self.assertEqual([point[2:5] for point in runs[late_wait][4:6]], [(590.25, "PORTABLE_TOOL_DOWNLOAD", [])] * 2)
        wrong = [f"{row}, stop after look {at}: {end} at {clock:g} s, {' '.join(bad)}" for row, points in runs.items() for at, _, clock, end, _, bad in points if bad]
        self.assertEqual(wrong[:5], [], f"{len(wrong)} of {sum(map(len, runs.values()))} points")
        on_time = {row: points[0][2] for row, points in runs.items() if row[0] < 589 and not row[5]}
        self.assertLessEqual(max(on_time.values()), 590)
        self.assertEqual(max(clock for row, clock in on_time.items() if not row[0]), 560, "every wait on time")
        # The shortest job that calls the script must have time left to say why it failed.
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
        jobs = [block for block in re.split(r"(?m)^  (?=[A-Za-z0-9_-]+:$)", workflow) if "install-portable-tool.ps1" in block]
        self.assertEqual(len(jobs), len(WINDOWS_RUNNER_JOBS))
        self.assertLess(590, 60 * min(int(re.search(r"(?m)^    timeout-minutes: (\d+)$", block)[1]) for block in jobs) / 3)


class PortableToolPinTests(unittest.TestCase):
    def test_the_pins_are_the_reviewed_archives(self) -> None:
        pins = json.loads((ROOT / "tools" / "dependencies" / "portable-tools.json").read_text(encoding="utf-8"))
        self.assertEqual(pins, {
            "python": {
                "version": (ROOT / ".python-version").read_text(encoding="utf-8").strip(),
                "url": "https://api.nuget.org/v3-flatcontainer/python/3.13.15/python.3.13.15.nupkg",
                "sha256": "05357887df50d3153efc681bdf432c321d3e2f9ce5788f99f4515b27e8fda0ac",
                "folder": "tools",
            },
            "mingw": {
                "version": "13.1.0",
                "url": "https://github.com/niXman/mingw-builds-binaries/releases/download/13.1.0-rt_v11-rev1/x86_64-13.1.0-release-posix-seh-msvcrt-rt_v11-rev1.7z",
                "sha256": "6b41fdf246756c04d2ac413d8835e347ffc18fdeda265f5310ac6aeb3c1dbbcf",
                "folder": "mingw64",
            },
        })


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
        runs_on = "    runs-on: windows-latest\n"
        skippable = workflow.replace(
            f"    needs: windows-dispatch-order\n    if: ${{{{ always() }}}}\n{runs_on}    timeout-minutes: 30",
            "    needs: windows-dispatch-order\n    if: ${{ !cancelled() && needs.windows-dispatch-order.result == 'success' }}\n"
            f"{runs_on}    timeout-minutes: 30",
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
        always_line = f"    needs: windows-dispatch-order\n    if: ${{{{ always() }}}}\n{runs_on}    timeout-minutes: 30"
        for label, replacement in (
            ("no if", f"    needs: windows-dispatch-order\n{runs_on}    timeout-minutes: 30"),
            ("quoted false", f'    needs: windows-dispatch-order\n    "if": ${{{{ false }}}}\n{runs_on}    timeout-minutes: 30'),
            ("plain false", f"    needs: windows-dispatch-order\n    if: ${{{{ false }}}}\n{runs_on}    timeout-minutes: 30"),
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
        # The two conditional steps are the two halves of the Python setup, one per kind of runner.
        self.assertEqual(
            re.findall(r"(?m)^\s+if:.*$", strip_comments(slot_job)),
            [DISPATCH_ORDER_IF, "        if: runner.environment == 'github-hosted'", "        if: runner.environment == 'self-hosted'"],
        )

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

    def test_every_checkout_step_gives_up_on_a_stalled_transfer(self) -> None:
        workflow_dir = ROOT / ".github" / "workflows"
        # factory-bridge.yml is not covered: demote-factory-bridge.ps1 pins its job body by hash,
        # and in-tree Agent Bridge CI changes are suspended.
        exempt = {"factory-bridge.yml"}
        paths = [*workflow_dir.glob("*.yml"), *workflow_dir.glob("*.yaml")]
        self.assertLessEqual(exempt, {path.name for path in paths})
        self.assertLessEqual({name for name, _ in CHECKOUT_INPUTS}, {path.name for path in paths} - exempt)
        sites = 0
        for path in paths:
            workflow = path.read_text(encoding="utf-8")
            # Anchors and aliases are refused everywhere, also where the step form is not asked.
            self.assertEqual(yaml_reuse_lines(workflow), [], path.name)
            if path.name in exempt:
                continue
            sites += len(re.findall(r"(?m)^ *- uses: actions/checkout@", workflow))
            with self.subTest(workflow=path.name):
                self.assertEqual(checkout_bound_problems(workflow), [])
                self.assertEqual(checkout_input_problems(path.name, workflow), [])
        self.assertGreaterEqual(sites, 17)

    def test_the_checkout_guard_pins_the_inputs_of_every_step(self) -> None:
        # The first changes keep the accepted form, so only the pin can see them. The last ones are refused
        # by both.
        router = "          fetch-depth: 0\n          ref: ${{ env.ROUTER_HEAD }}\n"
        gui ="\n  windows-gui-pilot:\n"
        plain = "        persist-credentials: false\n"
        shallow = "          fetch-depth: 1\n        timeout-minutes: 25\n"
        signed = "          persist-credentials: false\n          fetch-depth: 0\n        timeout-minutes: 25\n"
        for label, name, after, old, new, formed in (
            ("the router checks the base out", "tests.yml", "", router, router.replace("ROUTER_HEAD", "ROUTER_BASE"), True),
            ("the router checks the default ref out", "tests.yml", "", router, "          fetch-depth: 0\n", True),
            ("an added ref", "tests.yml", "", shallow, shallow.replace("        t", "          ref: ${{ env.OTHER }}\n        t"), True),
            ("an added ref in a release", "macOS-Intel.yml", "", plain, plain + "        ref: ${{ env.OTHER }}\n", True),
            ("a removed ref", "tests.yml", gui, "          ref: ${{ env.EXPECTED_ROUTE_HEAD }}\n", "", True),
            ("a removed depth", "tests.yml", "", shallow, "        timeout-minutes: 25\n", True),
            ("a ref written out", "tests.yml", "", router, "          fetch-depth: 0\n          ref: master\n", False),
            ("the credentials stay", "tests.yml", "", signed,signed.replace("false", "true"), False),
            ("the credentials stay by default", "tests.yml", "", signed, signed.partition("\n")[2], False),
            ("the credentials stay in a release", "macOS-Intel.yml", "", plain, plain.replace("false", "true"), False),
            ("the credentials stay in a release by default", "macOS-Intel.yml", "", plain, "", False),
        ):
            with self.subTest(label=label):
                workflow = (ROOT / ".github" / "workflows" / name).read_text(encoding="utf-8")
                self.assertEqual(checkout_input_problems(name, workflow), [])
                head, mark, tail = workflow.partition(after) if after else ("", "", workflow)
                self.assertIn(old, tail)
                changed = head + mark + tail.replace(old, new, 1)
                self.assertEqual(checkout_bound_problems(changed) == [], formed)
                self.assertNotEqual(checkout_input_problems(name, changed), [])

    def test_the_checkout_guard_refuses_full_history_without_the_watchdog(self) -> None:
        read = {
            name: (ROOT / ".github" / "workflows" / name).read_text(encoding="utf-8") for name in ("Linux.yml", "tests.yml")
        }
        step = prefetch_steps(read["tests.yml"])[PREFETCH_JOBS[0]][0]
        plain = "        persist-credentials: false\n"
        limit = "    runs-on: ubuntu-latest\n    timeout-minutes: 10\n    outputs:\n"
        router = "          ref: ${{ env.ROUTER_HEAD }}\n"
        for label, name, changes in (
            ("full history in the Linux release", "Linux.yml", ((plain, plain + "        fetch-depth: 0\n"),)),
            ("zero written as 00", "Linux.yml", ((plain, plain + "        fetch-depth: 00\n"),)),
            ("a depth beyond the history", "Linux.yml", ((plain, plain + "        fetch-depth: 2147483647\n"),)),
            ("the watchdog is missing in one job", "tests.yml", ((step + "\n", ""),)),
            ("another step in between", "tests.yml", ((step, step + "\n      - run: echo\n"),)),
            ("one watchdog is skipped, after a blank line", "tests.yml", ((step, step + "\n        if: false\n"),)),
            ("one watchdog is changed", "tests.yml", (("$stall = 120;", "$stall = 121;"),)),
            # The exception is for a job of 10 minutes, not for its name.
            (
                "the router as a long job",
                "tests.yml",
                ((limit, limit.replace("10", "30")), (router, router + "        timeout-minutes: 25\n")),
            ),
        ):
            with self.subTest(label=label):
                workflow = read[name]
                self.assertEqual(checkout_bound_problems(workflow), [])
                self.assertEqual(checkout_bound_problems(workflow.replace("\n", "\r\n")), [])
                for old, new in changes:
                    self.assertIn(old, workflow)
                    workflow = workflow.replace(old, new, 1)
                self.assertEqual(len(checkout_bound_problems(workflow)), 1)

    def test_the_checkout_bound_reader_refuses_each_unbounded_form(self) -> None:
        bounded = (
            "jobs:\n"
            "  one:\n"
            "    timeout-minutes: 30\n"
            "    steps:\n"
            "      - uses: actions/checkout@" + "a" * 40 + " # v5\n"
            "        with:\n"
            "          persist-credentials: false\n"
            "        timeout-minutes: 25\n"
            "        env:\n"
            '          GIT_HTTP_LOW_SPEED_LIMIT: "1000"\n'
            '          GIT_HTTP_LOW_SPEED_TIME: "120"\n'
            "      - run: echo\n"
            "        timeout-minutes: 1\n"
        )
        self.assertEqual(checkout_bound_problems(bounded), [])
        named = bounded.replace("      - uses:", "      - name: Check out\n        uses:")
        self.assertEqual(checkout_bound_problems(named), [])
        # A job of 10 minutes or less is itself the hard end: a shorter step limit would cut a slow
        # checkout that the job allows (adversary A1).
        short_job = bounded.replace("    timeout-minutes: 30", "    timeout-minutes: 10").replace(
            "        timeout-minutes: 25\n", ""
        )
        self.assertEqual(checkout_bound_problems(short_job), [])
        self.assertNotEqual(
            checkout_bound_problems(short_job.replace("        env:\n", "        timeout-minutes: 8\n        env:\n")), []
        )
        # A7: another spacing after the dash is the same step, never a traceback.
        wide = bounded.replace("      - uses:", "      -  uses:")
        for key in ("        with:", "        timeout-minutes: 25", "        env:"):
            wide = wide.replace(key, " " + key)
        wide = wide.replace("          persist", "           persist").replace("          GIT", "           GIT")
        self.assertEqual(checkout_bound_problems(wide), [])
        # A6: a quoted job key still starts that job.
        quoted_job = bounded.replace(
            "jobs:\n", "jobs:\n  other:\n    timeout-minutes: 30\n    steps:\n      - run: echo\n"
        ).replace('  one:\n    timeout-minutes: 30', '  "one":\n    timeout-minutes: 6')
        self.assertNotEqual(checkout_bound_problems(quoted_job), [])
        # Second pass A3, A4: YAML decodes an escaped key or value that no line search reads.
        self.assertNotEqual(
            checkout_bound_problems(
                short_job.replace("        env:\n", '        "\\u0074imeout-minutes": 8\n        env:\n')
            ),
            [],
        )
        hidden = '      - "uses": "actions/\\u0063heckout@' + "a" * 40 + '"\n'
        self.assertNotEqual(checkout_bound_problems(bounded + hidden), [])
        for label, old, new in (
            ("escaped hidden failure", "        env:\n", '        "\\u0063ontinue-on-error": true\n        env:\n'),
            # Second pass A5: over SSH the two HTTP variables do nothing.
            ("ssh transfer", "          persist-credentials: false\n", "          persist-credentials: false\n          ssh-key: k\n"),
            ("skipped checkout", "        env:\n", "        if: false\n        env:\n"),
            ("action named by a tag", "@" + "a" * 40 + " # v5", "@v5"),
            ("quoted hidden failure", "        env:\n", '        "continue-on-error": true\n        env:\n'),
            ("limit git cannot represent", '_LIMIT: "1000"', '_LIMIT: "9223372036854775808"'),
            ("limit too low to see a stall", '_LIMIT: "1000"', '_LIMIT: "1"'),
            ("stall time beyond the policy", '_TIME: "120"', '_TIME: "386"'),
            ("unreadably long value", '_TIME: "120"', '_TIME: "' + "9" * 4301 + '"'),
            ("limit inside the measured envelope", "timeout-minutes: 25", "timeout-minutes: 16"),
            ("no room for two failed tries", "timeout-minutes: 25", "timeout-minutes: 20"),
            ("no step limit", "        timeout-minutes: 25\n", ""),
            ("limit only in a comment", "        timeout-minutes: 25", "        # timeout-minutes: 25"),
            ("expression limit", "timeout-minutes: 25", "timeout-minutes: ${{ 25 }}"),
            ("limit too long", "timeout-minutes: 25", "timeout-minutes: 26"),
            ("limit not under the job's", "    timeout-minutes: 30", "    timeout-minutes: 25"),
            ("job has no limit", "    timeout-minutes: 30\n", ""),
            ("retries do not fit", "timeout-minutes: 25", "timeout-minutes: 6"),
            ("no env", "        env:\n", "        with-env:\n"),
            ("no speed limit", '          GIT_HTTP_LOW_SPEED_LIMIT: "1000"\n', ""),
            ("speed time zero", 'LOW_SPEED_TIME: "120"', 'LOW_SPEED_TIME: "0"'),
            ("misspelled", "GIT_HTTP_LOW_SPEED_TIME", "GIT_HTTP_LOW_SPEEDTIME"),
            ("hidden failure", "        env:\n", "        continue-on-error: true\n        env:\n"),
            ("flow-style step", "      - run: echo\n", "      - { uses: actions/checkout@v5 }\n"),
        ):
            with self.subTest(label=label):
                self.assertIn(old, bounded)
                self.assertNotEqual(checkout_bound_problems(bounded.replace(old, new, 1)), [])

    def test_the_checkout_bound_reader_sees_every_spelling_and_job_indent(self) -> None:
        # There is no YAML parser here: what each input means is fixed by how it is built.
        action = "actions/checkout@" + "a" * 40
        step = (
            "      - uses: " + action + "\n"
            "        with:\n"
            "          persist-credentials: false\n"
            "        timeout-minutes: 25\n"
            "        env:\n"
            '          GIT_HTTP_LOW_SPEED_LIMIT: "1000"\n'
            '          GIT_HTTP_LOW_SPEED_TIME: "120"\n'
        )
        bounded = "jobs:\n  one:\n    timeout-minutes: 30\n    steps:\n" + step + "      - run: echo\n"
        self.assertEqual(checkout_bound_problems(bounded), [])
        # A second, unbounded checkout in any spelling is never accepted (A1).
        spellings = {
            "plain": action,
            "double-quoted": f'"{action}"',
            "single-quoted": f"'{action}'",
            "unicode escape": '"' + action.replace("checkout", "\\u0063heckout") + '"',
            "hex escape": '"' + action.replace("checkout", "\\x63heckout") + '"',
            "escaped slash": '"' + action.replace("/", "\\/") + '"',
            "continued line": '"' + action.replace("checkout", "check\\\n          out") + '"',
            "folded": ">-\n          " + action,
            "next line": "\n          " + action,
        }
        layouts = {
            "block": "      - uses: VALUE\n",
            "dash alone": "      -\n        uses: VALUE\n",
            "flow": "      - {uses: VALUE}\n",
            "flow under a lone dash": "      -\n        {uses: VALUE, with: {persist-credentials: false}}\n",
            "escaped flow key": '      -\n        {"\\u0075ses": VALUE}\n',
            "question-mark key": "      - ? uses\n        : VALUE\n",
            "tagged key": "      - !!str uses: VALUE\n",
            "anchored key": "      - &key uses: VALUE\n",
        }
        for spelling, value in spellings.items():
            for layout, template in layouts.items():
                with self.subTest(spelling=spelling, layout=layout):
                    self.assertNotEqual(checkout_bound_problems(bounded + template.replace("VALUE", value)), [])
        # The real limit is 120 minutes and the checkout has none of its own. In no column may a line
        # of the job's block-scalar name pose as a short job limit (A3).
        unlimited = step.replace("        timeout-minutes: 25\n", "")
        self.assertNotEqual(unlimited, step)
        for column in range(3, 9):
            for posing in (5, 10):
                pad = " " * column
                text = " " * max(4, column + 1)
                workflow = (
                    f"jobs:\n  one:\n{pad}name: |\n{text}timeout-minutes: {posing}\n"
                    f"{pad}timeout-minutes: 120\n{pad}steps:\n{unlimited}"
                )
                with self.subTest(column=column, posing=posing):
                    self.assertNotEqual(checkout_bound_problems(workflow), [])
        shifted_ids = (
            "jobs:\n   short:\n    timeout-minutes: 10\n    steps:\n      - run: echo\n"
            "   long:\n    timeout-minutes: 120\n    steps:\n" + unlimited
        )
        self.assertNotEqual(checkout_bound_problems(shifted_ids), [])
        # A trailing comment that mentions the action does not make a step a checkout (A4).
        mentioned = bounded.replace(
            "      - run: echo\n", "      - name: Docs # see actions/checkout@v5\n        run: echo\n"
        )
        self.assertEqual(checkout_bound_problems(mentioned), [])
        # A step that begins with a lone dash is its own step, not part of the bounded one above.
        lone = "      -\n        uses: " + action + "\n"
        self.assertNotEqual(checkout_bound_problems(bounded.replace("      - run: echo\n", lone)), [])
        # Action names are not case sensitive.
        cased = "      - uses: " + action.replace("actions/checkout", "actions/Checkout") + "\n"
        self.assertNotEqual(checkout_bound_problems(bounded + cased), [])

    def test_a_checkout_that_recovers_inside_the_tries_is_not_cut(self) -> None:
        # The action's retry loop on a fake clock, for the two bounds TOGETHER: each failed try
        # lasts up to the stall time, each pause 10 s to the longest, and the last try is good and
        # takes up to the slowest fetch measured. The worst sum must fit the step limit.
        stall = int(CHECKOUT_STALL_ENV["GIT_HTTP_LOW_SPEED_TIME"])
        pauses = range(10, CHECKOUT_RETRY_PAUSE_SECONDS + 1)
        worst = max(
            sum(lost) + sum(waits) + good
            for failed in range(CHECKOUT_FETCH_TRIES)
            for lost in itertools.product(range(0, stall + 1, 10), repeat=failed)
            for waits in itertools.product(pauses, repeat=failed)
            for good in (1, 36, CHECKOUT_SLOWEST_GOOD_SECONDS)
        )
        self.assertEqual(worst, 2 * (stall + CHECKOUT_RETRY_PAUSE_SECONDS) + CHECKOUT_SLOWEST_GOOD_SECONDS)
        self.assertLess(worst, CHECKOUT_STEP_MINUTES * 60)
        # A full-history checkout can fetch twice; every try of both fetches stalled still ends.
        stalled = CHECKOUT_FETCH_TRIES * stall + (CHECKOUT_FETCH_TRIES - 1) * CHECKOUT_RETRY_PAUSE_SECONDS
        self.assertLess(2 * stalled, CHECKOUT_STEP_MINUTES * 60)

    def test_the_checkout_bound_reader_refuses_yaml_anchors_aliases_and_merge_keys(self) -> None:
        # An anchor lets YAML run a step in a job where no line of it is written.
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        head, router = workflow.split("\n  protected-check-route:\n", 1)
        aliased = (
            head + "\n  protected-check-route:\n" + router.replace("\n    steps:\n", "\n    steps: &checkout_steps\n", 1)
            + "\n  late-route:\n    runs-on: ubuntu-latest\n    timeout-minutes: 120\n"
            + "    env:\n      ROUTER_HEAD: ${{ github.sha }}\n    steps: *checkout_steps\n"
        )
        self.assertEqual(aliased.count("&checkout_steps"), 1)
        step = (
            "      - uses: actions/checkout@" + "a" * 40 + " # v5\n"
            "        with:\n"
            "          persist-credentials: false\n"
            f"        timeout-minutes: {CHECKOUT_STEP_MINUTES}\n"
            "        env:\n"
            '          GIT_HTTP_LOW_SPEED_LIMIT: "1000"\n'
            '          GIT_HTTP_LOW_SPEED_TIME: "120"\n'
        )
        bounded = "jobs:\n  one:\n    timeout-minutes: 30\n    steps:\n" + step
        self.assertEqual(checkout_bound_problems(bounded), [])
        for label, text in (
            ("the router job's steps on a long job", aliased),
            ("one checkout step", bounded.replace("      - uses:", "      - &co\n        uses:") + "      - *co\n"),
            ("one run step", bounded + "      - &a\n        run: echo\n      - *a\n"),
            ("merge key", bounded + "      - <<: *x\n"),
            ("merge key alone", bounded + "        <<: {shell: bash}\n"),
            ("unused anchor", bounded + "      - name: &unused Docs\n        run: echo\n"),
        ):
            with self.subTest(label=label):
                self.assertNotEqual(checkout_bound_problems(text), [])
        # What each input means is fixed by how it is built: these places hold structure.
        structure = (
            "      - MARK\n",
            "      -\n        MARK\n",
            "      - run: MARK\n",
            "      - name: x\n        with: MARK\n",
            "    strategy:\n      MARK\n",
            "      - !!str MARK\n",
            "    needs: [one, MARK]\n",
            "    needs: [one,\n      MARK]\n",
            "    env: {A: MARK}\n",
            "    env: {A: 'q', B: MARK}\n",
            "      - ? MARK\n        : v\n",
            "      - MARK : v\n",
            "      - name: 'a\n          b'\n        with: MARK\n",
            "--- MARK\n",
            "      - run:\tMARK\n",
            "      - run:\t|\n          echo\n        with: MARK\n",
        )
        for marker in ("&x", "*x", "&checkout-steps.1", "*checkout-steps.1"):
            for place in structure:
                with self.subTest(marker=marker, place=place):
                    self.assertNotEqual(checkout_bound_problems(bounded + place.replace("MARK", marker)), [])
        # A block scalar ends where the indentation does, and what follows is structure again.
        for header in ("|", ">", "|-", ">+", "|2", "|  # c", "&x |"):
            for owner in ("      - run: ", "      - name: x\n        run: ", '      - "run": '):
                text = owner + header + "\n          echo\n\n          *not-an-alias\n      - *x\n"
                lines = [n for n in yaml_reuse_lines(text)]
                with self.subTest(header=header, owner=owner):
                    self.assertEqual(lines[-1], text.count("\n"))
                    self.assertEqual(len(lines), 2 if "&" in header else 1)

    def test_the_checkout_bound_reader_takes_text_for_text(self) -> None:
        for label, text in (
            ("quoted filters", "    branches: ['release/*', \"*.x\"]\n    paths:\n      - '**/*.md'\n"),
            ("run body", "      - run: |\n          ls *.md && echo <<: *x\n          a && b\n          *) exit 1 ;;\n\n          &x\n"),
            ("folded if", "      - if: >-\n          a &&\n          b\n"),
            ("item block", "      - |\n        *x\n"),
            ("plain run", "      - run: ls *.md && echo &x\n"),
            ("plain run that goes on", "      - run: echo a\n          && echo b\n          *x\n"),
            ("plain value on its own line", "      - run:\n          echo\n          *x\n"),
            ("double quoted over lines", '      - run: "echo \\"\n          *x\n          &y"\n'),
            ("single quoted over lines", "      - run: 'it''s\n          *x'\n"),
            ("comment", "      - run: echo # *x &y <<:\n  # *x\n"),
            ("expression", "      - if: ${{ a && b }}\n        env: {A: 'x*', B: \"&\"}\n"),
            ("not a merge key", "      - run: cat <<'EOF'\n        env:\n          A: <<x\n"),
        ):
            with self.subTest(label=label):
                self.assertEqual(yaml_reuse_lines(text), [])
                # No text swallows the structure after it.
                then = text + "      - *x\n"
                self.assertEqual(yaml_reuse_lines(then), [then.count("\n")])

    def test_full_history_checkouts_fetch_first_under_a_watchdog(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        checkout = (
            "\n      - uses: actions/checkout@fbc6f3992d24b796d5a048ff273f7fcc4a7b6c09 # v5\n"
            "        with:\n"
            "          persist-credentials: false\n"
            "          fetch-depth: 0\n"
            f"        timeout-minutes: {CHECKOUT_STEP_MINUTES}\n"
            "        env:\n"
        )
        self.assertEqual(prefetch_wiring_problems(workflow), [])
        step = prefetch_steps(workflow)[PREFETCH_JOBS[0]][0]
        self.assertEqual(workflow.count(step + checkout), len(PREFETCH_JOBS))
        # Only the 10 minute router job checks the full history out without it.
        self.assertEqual(workflow.count("          fetch-depth: 0\n"), len(PREFETCH_JOBS) + 1)

        script = prefetch_script(workflow)
        self.assertIn(
            f"\n$stall = {PREFETCH_STALL_SECONDS}; $poll = {PREFETCH_POLL_SECONDS}; "
            f"$pause = {PREFETCH_PAUSE_SECONDS}; $tries = {PREFETCH_TRIES}\n",
            script,
        )
        # An earlier step can put any name into GITHUB_ENV, also one it builds from parts. It changes nothing
        # here: what the script reads is set by the step, by the script itself or by the runner.
        reads = set(re.findall(r"\$env:(\w+)", script)) - set(re.findall(r"(?m)^ *\$env:(\w+) = ", script))
        self.assertEqual({name for name in reads if not name.startswith(("GITHUB_", "RUNNER_"))}, set(PREFETCH_ENV))
        # The fetch is anonymous, and nothing that could hold a secret is printed.
        for word in ("token", "extraheader", "authorization", "environ", "trace2.envvars", "trace2.configparams", "${{"):
            self.assertNotIn(word, script.lower())
        self.assertEqual(checkout_bound_problems(workflow), [])
        self.assertEqual(yaml_reuse_lines(workflow), [])

    def test_the_watchdog_wiring_refuses_a_step_that_is_skipped_or_retuned(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        self.assertEqual(prefetch_wiring_problems(workflow), [])
        self.assertEqual(prefetch_wiring_problems(workflow.replace("\n", "\r\n")), [])
        step = prefetch_steps(workflow)[PREFETCH_JOBS[0]][0]
        name = f"      - name: {PREFETCH_STEP_NAME}\n"
        skip = "        if: github.event_name != 'merge_group'\n"
        first = "        run: |\n          # Fills .git before"
        leave = "          if ($env:GITHUB_EVENT_NAME -eq 'merge_group') { exit 0 }\n"
        poll = '          PREFETCH_POLL_SECONDS: "5"\n'
        stall, pause = '          PREFETCH_STALL_SECONDS: "120"\n', '          PREFETCH_PAUSE_SECONDS: "15"\n'
        limit = "        timeout-minutes: 25\n        # Fixed here"
        jobs = len(PREFETCH_JOBS)
        text, keys, outside = "not the pinned one", "has other keys", "outside the step"
        for label, old, new, count, reason in (
            ("the shell line ends before the script", '-Command "$ErrorActionPreference', '-Command "exit 0; $ErrorActionPreference', None, text),
            ("an error does not end the script", "$ErrorActionPreference = 'Stop'; ", "", None, keys),
            ("the script ends at its first line", first, first.replace("          #", leave + "          #"), jobs, text),
            ("the script is retuned", "          $done = $false;", "          $stall = 9999; $done = $false;", jobs, text),
            ("another stall time in the mapping", stall, stall.replace("120", "9999"), jobs, keys),
            ("another poll time in the mapping", poll, poll.replace("5", "9999"), jobs, keys),
            ("no pause in the mapping", pause, pause.replace("15", "0"), jobs, keys),
            ("a value missing in the mapping", poll, "", jobs, keys),
            ("one more value in the mapping", poll, poll + '          OTHER: "x"\n', jobs, keys),
            ("`if` on all seven steps", name, name + skip, jobs, keys),
            ("`if` after the script on all seven", step, step + skip, jobs, keys),
            ("env mapping", name, name + '        env:\n          PREFETCH_STALL_SECONDS: "0"\n', jobs, keys),
            ("env mapping after the script", step, step + "        env:\n          OTHER: x\n", jobs, keys),
            ("space before the colon", name, name + '        env:\n          PREFETCH_STALL_SECONDS : "0"\n', jobs, keys),
            ("space before the colon, on the job", "\n    steps:\n", '\n    env:\n      PREFETCH_POLL_SECONDS : "9"\n    steps:\n', None, outside),
            ("set by an earlier step", "\n    steps:\n", "\n    steps:\n      - run: echo prefetch_stall_seconds=0 >> $GITHUB_ENV\n", None, outside),
            ("set in the script", "          $done = $false", "          $env:PREFETCH_STALL_SECONDS = 0\n          $done = $false", jobs, "sets a setting"),
            ("another limit on all seven", limit, limit.replace("25", "26"), jobs, keys),
            ("one copy that differs", "$stall = 120;", "$stall = 121;", 1, "not the same in every job"),
            ("one copy that is missing", step, "", 1, "does not stand once in each"),
        ):
            with self.subTest(label=label):
                self.assertGreaterEqual(workflow.count(old), jobs)
                problems = prefetch_wiring_problems(workflow.replace(old, new, -1 if count is None else count))
                self.assertIn(reason, "\n".join(problems))

    def test_the_prefetch_step_limit_holds_one_cut_and_the_slowest_good_checkout(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        self.assertTrue(prefetch_script(workflow))
        cut = prefetch_cut_seconds()
        self.assertEqual(cut, 171)
        limit = PREFETCH_STEP_MINUTES * 60
        # Lost tries of any length up to the cut, each with its pause, then a good fetch.
        worst = {
            cuts: max(
                sum(lost) + cuts * PREFETCH_PAUSE_SECONDS + good
                for lost in itertools.product(range(0, cut + 1), repeat=cuts)
                for good in (1, 36, CHECKOUT_SLOWEST_GOOD_SECONDS)
            )
            for cuts in range(PREFETCH_TRIES)
        }
        self.assertEqual(worst, {0: 1015, 1: 1201, 2: 1387})
        self.assertLess(max(worst.values()), limit)
        # Only when each try stalls at its START does the script end the step by itself within this time.
        # A try that moves before it stalls takes longer; then the step limit is the bound.
        all_cut = PREFETCH_TRIES * cut + (PREFETCH_TRIES - 1) * PREFETCH_PAUSE_SECONDS
        self.assertEqual(all_cut, 543)
        self.assertLess(all_cut, limit)
        limits = workflow_job_timeouts(workflow)
        for job in PREFETCH_JOBS:
            self.assertLess(PREFETCH_STEP_MINUTES, limits[job], job)

    def test_the_prefetch_step_limit_holds_a_fetch_that_fails_and_is_tried_again(self) -> None:
        # r10. No stall: a lost try works, ends by itself with an error, and the next one starts. What the
        # checkout action got through on master must get through here.
        limit = PREFETCH_STEP_MINUTES * 60

        def here(lost: tuple[int, ...], good: int) -> int:
            # Each try can end during a look, and each lost one has its evidence and the pause.
            each = PREFETCH_EVIDENCE_SECONDS + PREFETCH_PAUSE_SECONDS
            return sum(lost) + len(lost) * each + good + (len(lost) + 1) * PREFETCH_LOOK_SECONDS

        def on_master(lost: tuple[int, ...], good: int) -> int:
            return sum(lost) + len(lost) * 10 + good  # the action's shortest pause

        # The path of the CI integrity key on 7bfe1b51. The limit was 1200 s.
        self.assertEqual((on_master((200,), 1015), here((200,), 1015)), (1225, 1262))
        self.assertLess(here((200,), 1015), limit)
        # At most this much longer than on master, so every path up to `sure` seconds there fits.
        lost_most = PREFETCH_TRIES - 1
        sure = limit - 1 - (here((0,) * lost_most, 0) - on_master((0,) * lost_most, 0))
        self.assertEqual(sure, 1426)
        paths = [
            (lost, good)
            for failed in range(PREFETCH_TRIES)
            for lost in itertools.product(range(0, 1500, 25), repeat=failed)
            for good in (1, 36, 200, 600, CHECKOUT_SLOWEST_GOOD_SECONDS)
        ]
        late = [path for path in paths if here(*path) >= limit]
        self.assertGreater(min(on_master(*path) for path in late), sure)
        self.assertGreater(sum(on_master(*path) <= sure for path in paths), 4000)
        # An Ubuntu shard has 30 minutes and about 703 s of tests, so master gets no longer path through.
        # A Windows job of 45 or 50 minutes could hold one: it is cut here, as a checkout of more than 25
        # minutes is by the limit of the checkout steps.
        limits = workflow_job_timeouts((ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8"))
        self.assertLess(limits["repo-hygiene-python-ubuntu-shard"] * 60 - 703, sure)

    def require_pwsh(self) -> None:
        for tool in ("pwsh", "git"):
            if not shutil.which(tool):
                if os.environ.get("GITHUB_ACTIONS") == "true":
                    self.fail(f"{tool} is missing on the hosted runner")
                self.skipTest(f"{tool} is not installed")

    def test_the_prefetch_watchdog_cuts_after_the_stall_time_and_never_before(self) -> None:
        # The script's own Step-PrefetchQuiet on a fake clock, for every timing input of the loop.
        self.require_pwsh()
        script = prefetch_script((ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8"))
        function = re.search(r"(?ms)^function Step-PrefetchQuiet.*?^\}\n", script)
        self.assertIsNotNone(function)
        sweep = textwrap.dedent(
            """
            $ErrorActionPreference = 'Stop'
            # Returns when the last look began and ended, or nothing when no look cut within the horizon.
            function Invoke-Loop($Stall, $Poll, $Look, $Sample, $LastMove, $CpuRate, $Horizon) {
              $state = @{ Mark = '0'; Cpu = 0.0; Seen = 0.0; Moved = [double]$Look }
              for ($now = [double]$Look; $now -le $Horizon; $now += $Look) {
                $now += $Poll
                $mark = [string][Math]::Min($now + $Sample * $Look, $LastMove)
                if ((Step-PrefetchQuiet $state $mark ($CpuRate * $now) $now ($now + $Look)) -ge $Stall) { return @($now, ($now + $Look)) }
              }
            }
            $points = 0; $early = 0; $late = 0
            foreach ($stall in 3, 30, 120) { foreach ($poll in 1, 5, 7) { foreach ($look in 0, 0.5, 1, 10) {
              foreach ($sample in 0, 1) { foreach ($twelfth in 0..24) {
                $last = $twelfth * ($poll + $look) / 12
                $points++
                $cut = Invoke-Loop $stall $poll $look $sample $last 0 1000
                if (-not $cut -or $cut[1] - [Math]::Max($last, $look) -gt $stall + 2 * $poll + 4 * $look + 1e-6) { $late++ }
                elseif ($cut[0] - $last -lt $stall - 1e-6) { $early++ }
              } }
              # CPU alone, in ms per second: 1 % of a core and less is a waiting git, more is work.
              foreach ($rate in 0, 1, 5, 9.9) { $points++; if (-not (Invoke-Loop $stall $poll $look 0 0 $rate 1000)) { $late++ } }
              foreach ($rate in 20, 100, 1000) { $points++; if (Invoke-Loop $stall $poll $look 0 0 $rate 400) { $early++ } }
            } } }
            "points=$points early=$early late=$late"
            """
        )
        # The control counts from the start of the look that saw the movement, which is too soon.
        too_soon = function.group(0).replace("$State.Moved = $After", "$State.Moved = $Before")
        self.assertNotEqual(too_soon, function.group(0))
        results = []
        with tempfile.TemporaryDirectory() as tmp:
            for body in (function.group(0), too_soon):
                path = Path(tmp) / "sweep.ps1"
                path.write_text(body + sweep, encoding="utf-8")
                done = subprocess.run(
                    ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(path)], text=True, capture_output=True, timeout=300
                )
                self.assertEqual(done.returncode, 0, done.stderr)
                results.append(done.stdout.strip())
        self.assertEqual(results[0], "points=2052 early=0 late=0")
        self.assertRegex(results[1], r"^points=2052 early=[1-9][0-9]* late=0$")

    def run_with_stand_ins(self, functions: tuple[str, ...], stand_ins: str, body: str = "") -> str:
        """Run ``stand_ins`` with the named functions of the script; BODY in it is the text ``body``."""
        self.require_pwsh()
        script = prefetch_script((ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8"))
        texts = [re.search(rf"(?ms)^function {name}\b.*?^\}}\n", script) for name in functions]
        self.assertTrue(all(texts), functions)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "stand-ins.ps1"
            path.write_text(
                "".join(found.group(0) for found in texts) + textwrap.dedent(stand_ins).replace("BODY", body), encoding="utf-8"
            )
            done = subprocess.run(
                ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(path)], text=True, capture_output=True, timeout=300
            )
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        return done.stdout.strip()

    def test_the_prefetch_step_takes_each_try_by_how_it_ended(self) -> None:
        # The script's own loop and Stop-PrefetchTree on a fake clock. The stand-in for the fetch ends by
        # itself at one time and, once killed, after a delay; whichever comes first gives its exit code.
        script = prefetch_script((ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8"))
        stand_ins = """
            $ErrorActionPreference = 'Stop'
            $never = [double]::PositiveInfinity
            class Fetch {
              static [double]$Now = 0
              static [double]$KilledAfter = 0
              [int]$Id = 7; [int]$Handle = 1; [double]$EndsAt; [int]$OwnCode; [double]$DiesAfter
              [double]$Began; [double[]]$Moves; [double]$KilledAt = [double]::PositiveInfinity
              [hashtable]$Work
              [double]Cpu() {
                # In ms: $Rate each second between $From and $Until, and one clock tick of 10 ms each $Every seconds.
                if (-not $this.Work) { return 0.0 }
                $w = $this.Work; $t = [Fetch]::Now - $this.Began
                if ($w.Every) { return 10 * [Math]::Floor(($t + $w.Phase) / $w.Every) }
                return $w.Rate * [Math]::Max(0.0, [Math]::Min($t, $w.Until) - $w.From)
              }
              [double]Until() { return [Math]::Min($this.EndsAt, $this.KilledAt + $this.DiesAfter) }
              [bool]WaitForExit([int]$Ms) {
                $limit = [Fetch]::Now + $Ms / 1000
                [Fetch]::Now = [Math]::Max([Fetch]::Now, [Math]::Min($limit, $this.Until()))
                return $this.Until() -le [Fetch]::Now
              }
              [void]Kill() {
                if ($this.KilledAt -gt [Fetch]::Now) { $this.KilledAt = [Fetch]::Now; [Fetch]::KilledAfter = [Fetch]::Now - $this.Began }
              }
            }
            Update-TypeData -TypeName Fetch -MemberType ScriptProperty -MemberName HasExited -Value { $this.Until() -le [Fetch]::Now }
            Update-TypeData -TypeName Fetch -MemberType ScriptProperty -MemberName ExitCode -Value {
              if ($this.EndsAt -le $this.KilledAt + $this.DiesAfter) { $this.OwnCode } elseif ($IsWindows) { -1 } else { 137 }
            }
            $clock = [pscustomobject]@{ Zero = 0.0 }
            $clock | Add-Member ScriptMethod Restart { $this.Zero = [Fetch]::Now }
            $clock | Add-Member ScriptProperty Elapsed { [timespan]::FromSeconds([Fetch]::Now - $this.Zero) }
            # A plan: its own end, its exit code, how long it lasts once killed, when its bytes grow, its CPU.
            function Start-Process {
              $p = $plan[$try - 1]
              [Fetch]@{ Began = [Fetch]::Now; EndsAt = [Fetch]::Now + $p[0]; OwnCode = $p[1]; DiesAfter = $p[2]; Moves = $p[3]; Work = $p[4] }
            }
            function Start-Sleep([double]$Seconds, [double]$Milliseconds) { [Fetch]::Now += $Seconds + $Milliseconds / 1000 }
            function Get-PrefetchTree { if (-not $git.HasExited) { $git } }
            # A look sees what has grown when it begins, takes $lookTime s and reads the CPU at its end.
            $lookTime = 0.0
            function Get-PrefetchLook {
              $grown = 0
              foreach ($at in $git.Moves) { if ($git.Began + $at -le [Fetch]::Now) { $grown++ } }
              [Fetch]::Now += $lookTime
              @{ Mark = "$grown"; Cpu = $git.Cpu() }
            }
            # The signs of life: the parent stops a run that gives none for long. The evidence gives one at each end.
            function Write-PrefetchSign {
              if ([Fetch]::Now - $signed -gt $longest) { $script:longest = [Fetch]::Now - $signed }
              $script:signed = [Fetch]::Now
            }
            function Write-PrefetchEvidence { $script:evidence++; Write-PrefetchSign; [Fetch]::Now += $evidenceTime; Write-PrefetchSign }
            function Get-ChildItem { }
            function git { $script:checkouts++ }
            function Write-Host([string]$Text) { $log.Add($Text) }
            $ws = $tmp = $objects = [System.IO.Path]::GetTempPath()
            $stall = 120; $poll = 5; $pause = 15; $tries = 3; $tree = @{}
            $loop = {
            BODY
            }
            $points = 0; $longest = 0.0; $wrong = [System.Collections.Generic.List[string]]::new()
            function Show-Group([string]$Name) { "$Name points=$points wrong=$($wrong.Count) $($wrong | Select-Object -First 3)".Trim(); $script:points = 0; $wrong.Clear() }
            # $want: how each try is reported, in order, and how the step ends. Not asked when $wantEvidence is -1.
            function Test-Point([string]$Name, $Plan, [double]$EvidenceTime, [string]$Want, [int]$WantEvidence) {
              $script:points++; $script:evidence = 0; $script:checkouts = 0; [Fetch]::KilledAfter = $never
              $script:signed = [Fetch]::Now
              $log =[System.Collections.Generic.List[string]]::new()
              try { . $loop; $end = 'green' } catch { $end = if ("$_" -match 'still running after 20 rounds') { 'survivor' } else { 'red' } }
              Write-PrefetchSign  # the time from the last sign to the end counts too
              $said = foreach ($line in $log) {
                if ($line -match '^checkout prefetch: try [0-9] (fetched|failed|cut|moves)') { $Matches[1] }
                if ($line.StartsWith('::warning::')) { 'warning' }
              }
              $got = "$($said -join ' ') $end checkouts=$checkouts"
              if ($WantEvidence -ge 0 -and ($got -ne $Want -or $evidence -ne $WantEvidence)) { $wrong.Add("${Name}: got $got evidence=$evidence, want $Want evidence=$WantEvidence") }
            }
            $good = @(1.0, 0, 0.0)
            # 1. One try against the clock. It stands still at 120 s, the evidence takes $e s, the look that
            # decides comes 5 s later, and a killed fetch lasts $d s more. Its own end counts up to the
            # moment it would have died.
            foreach ($e in 0, 5, 30) { foreach ($d in 0, 0.5, 9.5) { foreach ($at in @(0, 60) + @(46..68 | ForEach-Object { $_ * 2.5 })) { foreach ($code in 0, 128) {
              $own = $at -le 125 + $e + $d
              $first = if (-not $own) { 'cut fetched' } elseif ($code) { 'failed fetched' } else { 'fetched' }
              $seen = if ($at -gt 120 -or $code) { 1 } else { 0 }
              Test-Point "end $at code $code evidence $e dies $d" @(@($at, $code, $d), $good) $e "$first green checkouts=1" $seen
            } } } }
            Show-Group 'own end'
            # 2. A killed fetch that lasts: 20 rounds of 0.5 s and one more look.
            foreach ($quarter in 0..48) {
              $d = $quarter / 4
              $want = if ($d -le 10) { 'cut fetched green checkouts=1' } else { ' survivor checkouts=0' }
              Test-Point "dies after $d" @(@($never, 0, $d), $good) 0 $want 1
            }
            Test-Point 'never dies' @(@($never, 0, $never), $good) 0 ' survivor checkouts=0' 1
            Show-Group 'after a kill'
            # 3. Every row of three tries. Each way to end: plan, what is said, evidence printed.
            $ways = @{
              ok = @($good, 'fetched', 0); error = @(@(1.0, 128, 0.0), 'failed', 1); hang = @(@($never, 0, 0.0), 'cut', 1)
              lateok = @(@(121.0, 0, 0.0), 'fetched', 1); lateerror = @(@(121.0, 128, 0.0), 'failed', 1)
            }
            foreach ($a in $ways.Keys) { foreach ($b in $ways.Keys) { foreach ($c in $ways.Keys) {
              $said = @(); $seen = 0
              foreach ($way in $a, $b, $c) { $said += $ways[$way][1]; $seen += $ways[$way][2]; if ($way -like '*ok') { break } }
              $end = if ($said -contains 'fetched') { 'green checkouts=1' } elseif ($said -contains 'cut') { 'red checkouts=0' } else { 'warning green checkouts=0' }
              Test-Point "$a $b $c" @($ways[$a][0], $ways[$b][0], $ways[$c][0]) 5 "$($said -join ' ') $end" $seen
            } } }
            Show-Group 'three tries'
            # 4. It stands still at 120 s and the evidence takes 5 s. The look at 130 s decides. First the
            # three plain cases.
            Test-Point 'grows and ends well' @(@(200.0, 0, 0.0, @(121.0)), $good) 5 'moves fetched green checkouts=1' 1
            if ([Fetch]::KilledAfter -ne $never) { $wrong.Add("a fetch that moved was killed after $([Fetch]::KilledAfter)") }
            Test-Point 'does not grow' @(@(200.0, 0, 0.0, @()), $good) 5 'cut fetched green checkouts=1' 1
            if ([Fetch]::KilledAfter -ne 130) { $wrong.Add("a still fetch was killed after $([Fetch]::KilledAfter)") }
            # Seen at 125 s. Still for 120 s at 245 s, and evidence and one more look take 10 s again.
            Test-Point 'grows and stops for good' @(@($never, 0, 0.0, @(121.0)), $good) 5 'moves cut fetched green checkouts=1' 2
            if ([Fetch]::KilledAfter -ne 255) { $wrong.Add("a fetch that stopped for good was killed after $([Fetch]::KilledAfter)") }
            # It ends at 100 s after it grew inside the evidence or the 5 s after it: never cut, and a failure
            # has its own evidence.
            foreach ($e in 0, 0.5, 5, 30) { foreach ($half in 1..(2 * $e + 10)) { foreach ($code in 0, 128) {
              $at = 120 + $half / 2
              $want = if ($code) { 'moves failed fetched' } else { 'moves fetched' }
              Test-Point "grows at $at, code $code, evidence $e" @(@(($at + 100), $code, 0.0, @($at)), $good) $e "$want green checkouts=1" $(if ($code) { 2 } else { 1 })
            } } }
            # It grows once or twice and then never again. Whatever the times: it is cut, but not before it was
            # still for the stall time, and no later than the bound of one cut with two evidences, each with
            # the reading after it and one ordinary look.
            foreach ($lookTime in 0.0, 1.0) { foreach ($e in 0, 5, 30) { foreach ($at in 0, 60, 115, 119, 120, 120.5, 121, 124, 125, 126, 131, 150, 151, 152, 160) {
              foreach ($gap in 0, 3, 60, 121, 126) {
                $at2 = $at + $gap
                Test-Point 'sweep' @(@($never, 0, 0.0, @($at, $at2)), $good) $e '' -1
                $end = [Fetch]::KilledAfter
                $last = 0.0
                foreach ($m in $at, $at2) { if ($m -le $end - $lookTime) { $last = $m } }
                if ($end -lt $last + $stall) { $wrong.Add("moves at $at and ${at2}, evidence $e, look ${lookTime}: killed after $end") }
                if ($end -gt $last + $stall + 2 * $poll + 4 * $lookTime + 2 * ($e + $poll + 2 * $lookTime)) { $wrong.Add("moves at $at and ${at2}, evidence $e, look ${lookTime}: killed only after $end") }
              }
            } } }
            $lookTime = 0.0
            Show-Group 'moves again'
            # 5. CPU alone, no byte and no text. More than 1 % of a core over a poll is work, as in every look:
            # 50 ms in 5 s. First 250 ms at the end of a long evidence and one clock tick in a short one.
            Test-Point 'works from 149.75 s' @(@(400.0, 0, 0.0, @(), @{ From = 149.75; Until = $never; Rate = 1000 }), $good) 30 'moves fetched green checkouts=1' 1
            Test-Point 'one tick at 120.25 s' @(@($never, 0, 0.0, @(), @{ Every = 5; Phase = 4.75 }), $good) 0.5 'cut fetched green checkouts=1' 1
            # It works for 3 s while the evidence is read, and never again.
            Test-Point 'works from 122 to 125 s' @(@($never, 0, 0.0, @(), @{ From = 122; Until = 125; Rate = 1000 }), $good) 30 'moves cut fetched green checkouts=1' 2
            # It begins to work at each point of the evidence and goes on: never cut above 1 %, cut at or below it.
            foreach ($e in 0, 0.5, 5, 30) { foreach ($half in 0..(2 * $e)) { foreach ($rate in 0, 9.9, 11, 1000) {
              $from = 120 + $half / 2; $works = $rate -gt 10
              $work = @{ From = $from; Until = $never; Rate = $rate }
              $want = if ($works) { 'moves fetched' } else { 'cut fetched' }
              Test-Point "works from $from at $rate, evidence $e" @(@(($from + 200), 0, 0.0, @(), $work), $good) $e "$want green checkouts=1" 1
              $end = [Fetch]::KilledAfter
              if ($end -ne $(if ($works) { $never } else { 125 + $e })) { $wrong.Add("works from $from at $rate, evidence ${e}: killed after $end") }
              if ($works) {
                $lookTime = 1.0
                Test-Point 'slow looks' @(@(($from + 200), 0, 0.0, @(), $work), $good) $e '' -1
                if ([Fetch]::KilledAfter -ne $never) { $wrong.Add("works from $from at $rate, evidence $e, slow looks: killed after $([Fetch]::KilledAfter)") }
                $lookTime = 0.0
              }
            } } }
            # A waiting git: one or four clock ticks in each 5 s, from every phase. It is cut on time.
            foreach ($e in 0, 0.5, 5, 30) { foreach ($every in 5, 1.25) { foreach ($quarter in 0..19) {
              $idle = @{ Every = $every; Phase = $quarter / 4 }
              Test-Point "a tick each $every s, phase $($idle.Phase), evidence $e" @(@($never, 0, 0.0, @(), $idle), $good) $e 'cut fetched green checkouts=1' 1
              if ([Fetch]::KilledAfter -ne 125 + $e) { $wrong.Add("a tick each $every s, phase $($idle.Phase), evidence ${e}: killed after $([Fetch]::KilledAfter)") }
            } } }
            Show-Group 'works by CPU'
            "longest time without a sign: $longest s"
            """
        output = self.run_with_stand_ins(
            ("Step-PrefetchQuiet", "Stop-PrefetchTree"), stand_ins, script[script.index("$done = $false") :]
        )
        self.assertEqual(
            output.splitlines(),
            [
                "own end points=450 wrong=0",
                "after a kill points=50 wrong=0",
                "three tries points=125 wrong=0",
                "moves again points=675 wrong=0",
                "works by CPU points=613 wrong=0",
                # r28: over all these points, with looks of 0 and 1 s and evidence of 0 to 30 s.
                f"longest time without a sign: {PREFETCH_LONGEST_GAP_SECONDS} s",
            ],
        )

    def test_the_prefetch_tree_holds_only_the_processes_of_the_fetch(self) -> None:
        tree = """
            $ErrorActionPreference = 'Stop'
            $zero = [datetime]'2026-12-27T00:00:00'
            function Row([int]$Id, [double]$Start, [int]$Parent) {
              [pscustomobject]@{ Id = $Id; StartTime = $zero.AddSeconds($Start); Parent = $(if ($Parent) { [pscustomobject]@{ Id = $Parent } }) }
            }
            function Get-Process { $rows }
            $tree = @{}; $git = [pscustomobject]@{ Id = 10; HasExited = $false }
            # 12 is older than the fetch whose pid it names as parent, so its real parent had that pid before.
            $rows = @((Row 10 100 1), (Row 11 101 10), (Row 12 95 10), (Row 13 102 11), (Row 14 100 1))
            "first: $((Get-PrefetchTree).Id -join ',')"
            # The fetch and 11 have ended. Another process has the pid 11 now, 30 ms from the old start.
            $git.HasExited = $true
            $rows = @((Row 11 101.03 1), (Row 13 102 0), (Row 14 100 1), (Row 15 103 11), (Row 16 104 13))
            "then: $((Get-PrefetchTree).Id -join ',')"
            Remove-Item function:Get-Process
            # On this platform one process has the same start time in every listing.
            $reads = foreach ($n in 1..5) { foreach ($p in Get-Process) { if ($p.Id -eq $PID) { $p.StartTime.Ticks; $p.Parent.StartTime.Ticks } } }
            "reads: $($reads.Count) starts: $(@($reads | Sort-Object -Unique).Count)"
            """
        self.assertEqual(
            self.run_with_stand_ins(("Get-PrefetchTree",), tree).splitlines(),
            ["first: 10,11,13", "then: 13,16", "reads: 10 starts: 2"],
        )

    def test_the_prefetch_evidence_shows_only_the_connections_of_the_fetch(self) -> None:
        # The Linux branch, with a stand-in for `ss`: one line for each connection.
        connections = """
            $ErrorActionPreference = 'Stop'
            $evidence = ${function:Write-PrefetchEvidence}.ToString().Replace('$IsLinux', '$true').Replace('$IsWindows', '$false')
            $objects = $env:GIT_TRACE2_PERF = $env:GIT_TRACE_CURL = [System.IO.Path]::GetTempFileName()
            function Get-PrefetchTree { foreach ($id in $fetch) { [pscustomobject]@{ Id = $id; ProcessName = 'git'; TotalProcessorTime = [timespan]0; StartTime = [datetime]::UtcNow } } }
            function ss { $connections -split '\\r?\\n' }
            function Write-PrefetchSign { 'sign of life' }
            function Write-Host([string]$Text) { if ($Text.StartsWith('tcp: ') -or $Text.Contains('tcp incomplete')) { $Text } }
            $connections = @'
            BODY
            '@
            foreach ($fetch in @(2147480012, 2147480040), @()) {
              & ([scriptblock]::Create($evidence)) 1 $objects
              "fetch $($fetch.Count)"
            }
            Remove-Item -LiteralPath $objects
            """
        head, tail = "0 0 10.0.0.4:5000 192.0.2.1:443 ", " timer:(keepalive,12sec,0) cubic rto:204 bytes_received:71"
        # Every list of one to three owners. What must be printed follows from how the list is built.
        ours = ('("git-remote-http",pid=2147480012,fd=5)', '("git",pid=2147480040,fd=5)')
        foreign = (
            '("agent",pid=2147480099,fd=5)',
            '("git",pid=2147480098,fd=2147480012)',
            '("git",pid=214748001,fd=5)',
            '("a b)(,users:((",pid=2147480097,fd=5)',
        )
        # A process name can hold a quote (at most 15 bytes): such a list cannot be taken apart.
        unclear = ('("a",pid=1,fd=2)",pid=2147480096,fd=5)', '("git",pid=2147480012,proc_ctx=x,fd=5)')
        lines, printed = [], []
        for count in (1, 2, 3):
            for owners in itertools.product(ours + foreign + unclear, repeat=count):
                lines.append(f"{head}users:({','.join(owners)}){tail}")
                # r10: one owner outside the fetch, and the whole connection is left out.
                if set(owners) <= set(ours):
                    printed.append(f"tcp: {lines[-1]}")
        self.assertEqual((len(lines), len(printed)), (584, 14))
        # No owner, a cut line, and one with something after its list that may name a process.
        whole = f"{head}users:({ours[0]})"
        lines += ["", head + tail, whole[:-1], whole[:-9], f"{whole} users:({foreign[0]})", foreign[0] + whole]
        self.assertEqual(
            self.run_with_stand_ins(("Write-PrefetchEvidence",), connections, "\n".join(lines)).splitlines(),
            # r28: a sign before and after all that it reads.
            ["sign of life", *printed, "sign of life", "fetch 2", "sign of life", "sign of life", "fetch 0"],
        )

    def run_prefetch(self, root: Path, upload_pack: str = "", **changes: str) -> tuple[int, str, Path]:
        """Run the workflow's own step on a small repository. ``upload_pack`` is Python that serves it."""
        self.require_pwsh()
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        found = prefetch_steps(workflow).get(PREFETCH_JOBS[0])
        self.assertTrue(found, "the workflow has no prefetch step")
        shell = re.search(r"(?m)^        shell: (.+)$", found[0]).group(1)

        env = {name: value for name, value in os.environ.items() if not name.upper().startswith(("GIT_", "PREFETCH_"))}
        config = root / "global.gitconfig"
        env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=str(config))
        bare, source, workspace, temp = (root / name for name in ("bare.git", "source", "workspace", "temp"))
        lines = [
            "[user]\n\tname = t\n\temail = t@example.invalid\n",
            f'[url "{bare.as_uri()}"]\n\tinsteadOf = https://prefetch.invalid/o/r\n',
        ]
        if upload_pack:
            server = root / "upload_pack.py"
            server.write_text(textwrap.dedent(upload_pack), encoding="utf-8")
            command = f'\\"{Path(sys.executable).as_posix()}\\" -I \\"{server.as_posix()}\\"'
            lines.append(f'[remote "origin"]\n\tuploadpack = "{command}"\n')
        config.write_text("".join(lines), encoding="utf-8")

        def run_git(*args: str) -> str:
            return subprocess.run(["git", *args], env=env, text=True, capture_output=True, check=True).stdout.strip()

        for folder in (source, workspace, temp):
            folder.mkdir(exist_ok=folder == workspace)
        run_git("init", "--quiet", "--initial-branch=master", str(source))
        # More than 100 objects, so that git indexes the pack as it does for the real repository.
        for number in range(128):
            (source / f"blob-{number}.bin").write_bytes(os.urandom(16 * 1024))
        run_git("-C", str(source), "add", ".")
        run_git("-C", str(source), "commit", "--quiet", "-m", "one")
        run_git("-C", str(source), "tag", "v1")
        run_git("-C", str(source), "branch", "side")
        run_git("-C", str(source), "commit", "--quiet", "--allow-empty", "-m", "two")
        run_git("clone", "--quiet", "--bare", str(source), str(bare))

        env.update(
            GITHUB_WORKSPACE=str(workspace),
            RUNNER_TEMP=str(temp),
            GITHUB_SERVER_URL="https://prefetch.invalid",
            GITHUB_REPOSITORY="o/r",
            GITHUB_SHA=run_git("--git-dir", str(bare), "rev-parse", "master"),
            PREFETCH_STALL_SECONDS="3",
            PREFETCH_POLL_SECONDS="1",
            PREFETCH_PAUSE_SECONDS="0",
        )
        env.update(changes)
        step = root / "step.ps1"
        step.write_text(prefetch_script(workflow), encoding="utf-8")
        command_line = [part.replace("{0}", str(step)) for part in shlex.split(shell)]
        done = subprocess.run(
            command_line, cwd=workspace, env=env, text=True, encoding="utf-8", errors="replace", capture_output=True, timeout=300
        )
        self.assertFalse(list(root.rglob("*.lock")))
        return done.returncode, done.stdout + done.stderr, workspace

    def assert_prefetched(self, root: Path, workspace: Path) -> None:
        bare = root / "bare.git"
        refs = git(bare, "for-each-ref", "--format=%(objectname) %(refname)").stdout
        self.assertEqual(refs.count("\n"), 3)
        self.assertEqual(
            git(workspace, "for-each-ref", "--format=%(objectname) %(refname)").stdout.split("\n"),
            sorted(refs.replace(" refs/heads/", " refs/remotes/origin/").split("\n"), key=lambda line: line[41:] or "~"),
        )
        self.assertEqual(git(workspace, "rev-parse", "HEAD").stdout, git(bare, "rev-parse", "master").stdout)
        # What the checkout action asks before it keeps the folder.
        self.assertEqual(git(workspace, "config", "--local", "--get", "remote.origin.url").stdout, "https://prefetch.invalid/o/r\n")
        self.assertEqual(git(workspace, "symbolic-ref", "--quiet", "HEAD", check=False).returncode, 1)
        self.assertEqual(git(workspace, "status", "--porcelain").stdout, "")
        for command in (("submodule", "status"), ("clean", "-ffdx"), ("reset", "--hard", "HEAD")):
            git(workspace, *command)

    def test_the_prefetch_step_fetches_every_branch_and_tag(self) -> None:
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            root = Path(tmp).resolve()
            code, output, workspace = self.run_prefetch(root)
            self.assertEqual(code, 0, output)
            self.assertEqual(output.count(" fetched in "), 1, output)
            self.assertNotIn("evidence", output)
            self.assert_prefetched(root, workspace)

    def test_the_prefetch_step_leaves_the_kept_folder_of_a_self_hosted_runner_alone(self) -> None:
        # r18: with CI_MQ_SELF_HOSTED on, merge queue jobs start in the folder that the job before them left. The
        # step was written for a fresh machine: `git remote add` ends with an error there.
        for label, remote in (("a checkout", True), ("a .git without a remote", False)):
            with self.subTest(label=label), tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
                root = Path(tmp).resolve()
                kept = root / "workspace"
                kept.mkdir()
                git(kept, "init", "--quiet")
                if remote:
                    git(kept, "remote", "add", "origin", "https://prefetch.invalid/o/r")
                (kept / "kept.txt").write_text("kept", encoding="utf-8")
                before = {path: path.read_bytes() if path.is_file() else None for path in kept.rglob("*")}
                code, output, workspace = self.run_prefetch_like_the_runner(root)
                self.assertEqual(code, 0, output)
                self.assertIn("checkout prefetch: not needed, the folder already holds a .git; the checkout action fetches", output)
                self.assertNotIn("try 1 starts", output)
                self.assertEqual({path: path.read_bytes() if path.is_file() else None for path in workspace.rglob("*")}, before)
                self.assertEqual(list((root / "temp").iterdir()), [])

    def test_a_prefetch_whose_tries_all_fail_leaves_the_fetch_to_the_checkout_action(self) -> None:
        refuse = "import sys\nsys.exit(1)\n"
        for label, upload_pack, changes in (
            ("the server refuses", refuse, {}),
            ("the commit does not exist", "", {"GITHUB_SHA": "1" * 40}),
        ):
            with self.subTest(label=label), tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
                root = Path(tmp).resolve()
                code, output, workspace = self.run_prefetch(root, upload_pack, **changes)
                self.assertEqual(code, 0, output)
                self.assertRegex(output, r"(?m)^::warning::checkout prefetch: no try of 3 fetched the history")
                self.assertEqual(len(re.findall(r"try \d failed with code [1-9]", output)), PREFETCH_TRIES, output)
                self.assertNotIn(" cut after ", output)
                # What the pinned action does with such a folder (prepareExistingDirectory): the URL is its
                # own, so it goes on to the reset. That fails, because HEAD names no commit, and a failed
                # reset makes it empty the folder and begin anew.
                url = "https://prefetch.invalid/o/r"
                self.assertEqual(git(workspace, "config", "--local", "--get", "remote.origin.url").stdout, url + "\n")
                for command in (("rev-parse", "--symbolic-full-name", "--branches"), ("submodule", "status"), ("clean", "-ffdx")):
                    git(workspace, *command)
                self.assertNotEqual(git(workspace, "reset", "--hard", "HEAD", check=False).returncode, 0)
                self.assertEqual([path.name for path in workspace.iterdir()], [".git"])
                shutil.rmtree(workspace / ".git")
                git(workspace, "init")
                git(workspace, "remote", "add", "origin", url)
                signed_in = ("-c", f"url.{(root / 'bare.git').as_uri()}.insteadOf={url}", "-c", "protocol.version=2")
                refs = ("+refs/heads/*:refs/remotes/origin/*", "+refs/tags/*:refs/tags/*")
                git(workspace, *signed_in, "fetch", "--prune", "--no-recurse-submodules", "origin", *refs)
                git(workspace, "checkout", "--progress", "--force", "refs/remotes/origin/master")
                self.assert_prefetched(root, workspace)

    def test_a_prefetch_that_cannot_check_the_commit_out_fails_the_step(self) -> None:
        # The branches arrive, but there is nothing to check out.
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            code, output, _ = self.run_prefetch(Path(tmp).resolve(), GITHUB_SHA="")
            self.assertNotEqual(code, 0, output)
            self.assertIn("non-zero exit code", output)
            self.assertNotIn("::warning::", output)

    def test_the_prefetch_step_cuts_a_hung_fetch_and_leaves_other_git_processes_alone(self) -> None:
        # Each hung server holds a connection to this test, so its end is seen here. The other git is
        # busy all the time: it must neither be stopped nor keep the watchdog from seeing the stall.
        with (
            tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp,
            socket.create_server(("127.0.0.1", 0)) as listener,
        ):
            root = Path(tmp).resolve()
            hang = f"""
                import socket, time
                held = socket.create_connection(("127.0.0.1", {listener.getsockname()[1]}))
                time.sleep(600)
                """
            other = subprocess.Popen(
                ["git", "hash-object", "--stdin"], cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE
            )
            stop = threading.Event()

            def feed() -> None:
                while not stop.is_set():
                    other.stdin.write(b"\0" * (4 << 20))
                    stop.wait(0.02)

            feeder = threading.Thread(target=feed, daemon=True)
            feeder.start()
            try:
                code, output, _ = self.run_prefetch(root, hang)
                survived = other.poll() is None and feeder.is_alive()
            finally:
                stop.set()
                feeder.join(30)
                hashed = other.communicate(timeout=30)[0]
            self.assertNotEqual(code, 0, output)
            cuts = [int(seconds) for seconds in re.findall(r"try \d cut after (\d+) s, nothing moved for", output)]
            self.assertEqual(len(cuts), PREFETCH_TRIES, output)
            self.assertGreaterEqual(min(cuts), 3)
            groups = re.findall(r"(?s)::group::checkout prefetch try \d evidence\n(.*?)::endgroup::", output)
            # On a busy machine a server can still be starting when the first evidence is read: it moves again.
            self.assertEqual(len(groups), PREFETCH_TRIES + output.count(" moves again, "), output)
            for group in groups:
                self.assertIn("process: pid ", group)
                self.assertIn("trace2: ", group)
            self.assertIn("no try of 3 fetched the history", output)
            self.assertTrue(survived, "a git process outside the tree of the fetch was stopped")
            self.assertEqual(other.returncode, 0)
            self.assertRegex(hashed, rb"^[0-9a-f]{40}")
            listener.settimeout(5)
            for _ in range(PREFETCH_TRIES):
                with listener.accept()[0] as held:
                    held.settimeout(10)
                    try:
                        self.assertEqual(held.recv(1), b"", "a hung server is still running")
                    except ConnectionResetError:
                        pass  # it was stopped

    def test_the_prefetch_step_recovers_after_a_hung_try(self) -> None:
        # The first server leaves a lock and a part of a pack behind and hangs; the second one serves.
        serve_second = """
            import pathlib, subprocess, sys, time
            root = pathlib.Path(__file__).parent
            if not (root / "hung").exists():
                (root / "hung").touch()
                (root / "workspace/.git/shallow.lock").touch()
                (root / "workspace/.git/objects/pack").mkdir(exist_ok=True)
                (root / "workspace/.git/objects/pack/tmp_pack_left").write_bytes(b"x")
                time.sleep(600)
            sys.exit(subprocess.call(["git", "upload-pack", sys.argv[-1]]))
            """
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            root = Path(tmp).resolve()
            code, output, workspace = self.run_prefetch(root, serve_second)
            self.assertEqual(code, 0, output)
            # The evidence is read while the fetch still runs; it is called cut once it has been stopped.
            self.assertRegex(
                output,
                r"(?s)try 1 stands still: nothing moved for .*process: pid .*try 1 cut after \d+ s, nothing moved for .*try 2 fetched in ",
            )
            self.assertRegex(output, r"pack file: tmp_pack_left 1 bytes")
            self.assertEqual(list((workspace / ".git" / "objects").rglob("tmp_*")), [])
            self.assert_prefetched(root, workspace)

    def test_the_prefetch_step_never_cuts_a_slow_fetch_that_moves(self) -> None:
        relay = """
            import subprocess, sys, time
            real = subprocess.Popen(["git", "upload-pack", sys.argv[-1]], stdout=subprocess.PIPE)
            while chunk := real.stdout.read1(16384):
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
                time.sleep(0.2)
            sys.exit(real.wait())
            """
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            root = Path(tmp).resolve()
            code, output, workspace = self.run_prefetch(root, relay, PREFETCH_SILENT_SECONDS="20")
            self.assertEqual(code, 0, output)
            self.assertNotIn(" cut after ", output)
            # r28: nor does the parent stop its run, which gives signs of life all the time.
            self.assertNotIn("gave no sign of life", output)
            fetched = re.findall(r"try (\d) fetched in (\d+) s", output)
            self.assertEqual([number for number, _ in fetched], ["1"], output)
            self.assertGreater(int(fetched[0][1]), 20, "the fetch must outlast the limit for a silent run")
            self.assert_prefetched(root, workspace)

    def test_the_two_prefetch_runs_fit_into_the_step_limit(self) -> None:
        workflow = (ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8")
        parent = prefetch_parent(prefetch_script(workflow))
        self.assertTrue(parent, "the script has no part that bounds a run")
        numbers = [
            re.findall(pattern, parent)
            for pattern in (r"\$silent = (\d+)\n", r"\$clear\.WaitForExit\((\d+)\)", r"\$run\.WaitForExit\((\d+)\)", r"in (1, 2)\) \{\n")
        ]
        self.assertEqual(numbers, [["180"], ["60000"], ["10000"], ["1, 2"]])
        silent, clear, end = int(numbers[0][0]), int(numbers[1][0]) // 1000, int(numbers[2][0]) // 1000
        self.assertEqual(silent, PREFETCH_SILENT_SECONDS)
        limit = PREFETCH_STEP_MINUTES * 60
        # A run that is silent from its start: the parent sees it up to one wait late.
        dead = silent + PREFETCH_POLL_SECONDS + clear + end
        self.assertEqual(dead, 255)
        self.assertLess(PREFETCH_RUNS * dead, limit)
        # 30 s are allowed for the start of a run, `git init` and the last checkout; 88 hosted jobs took 13 s.
        around, slowest = 30, CHECKOUT_SLOWEST_GOOD_SECONDS
        self.assertEqual((around + slowest, dead + around + slowest), (1045, 1300))
        self.assertLess(dead + around + slowest, limit)
        # A healthy run is far from the limit for silence: six times its longest gap.
        self.assertEqual(PREFETCH_LONGEST_GAP_SECONDS, PREFETCH_EVIDENCE_SECONDS)
        self.assertGreaterEqual(silent, 6 * PREFETCH_LONGEST_GAP_SECONDS)
        # What can hang stands in the children, never in the parent.
        code = re.sub(r"(?m)^ *#.*\n", "", parent)
        self.assertNotRegex(code, r"(?i)Get-Process|Get-ChildItem|Get-Item|Get-Content|Remove-Item|Test-Path|(?<!\.)\bgit\b|Kill\([^)]")
        for value in ("9999", "0"):
            retuned = workflow.replace('PREFETCH_SILENT_SECONDS: "180"', f'PREFETCH_SILENT_SECONDS: "{value}"')
            self.assertIn("has other keys", "\n".join(prefetch_wiring_problems(retuned)))

    def test_a_held_prefetch_sign_silences_no_run_and_a_kept_folder_survives_the_stop(self) -> None:
        # r28, the script's own functions for the signs and its own clean-up, with real files.
        script = prefetch_script((ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8"))
        clear = re.search(r"(?ms)^if \(\$args\[0\] -eq 'clear'\) \{\n(.*?)^\}\n", script)
        self.assertIsNotNone(clear)
        stand_ins = """
            $ErrorActionPreference = 'Stop'
            $tmp = (New-Item -ItemType Directory -Path (Join-Path ([System.IO.Path]::GetTempPath()) ([guid]::NewGuid()))).FullName
            $ws = Join-Path $tmp 'workspace'; $sign = Join-Path $tmp 'sign'
            function Write-Host([string]$Text) { $said.Add($Text) }
            $said = [System.Collections.Generic.List[string]]::new()
            $clear = {
            BODY
            }
            # No sign: the run stood still before its look for a kept .git, or it found one.
            $signs = @{ Number = 0 }
            $null = New-Item -ItemType Directory -Path "$ws/.git"
            & $clear clear 2147480012
            "kept: $(Test-Path -LiteralPath "$ws/.git")"
            # Each sign counts while another program holds all the files of the signs before it.
            $held = [System.Collections.Generic.List[object]]::new()
            $counts = foreach ($n in 1..4) {
              Write-PrefetchSign
              $signs = @{ Number = 0 }  # another process asks
              Read-PrefetchSign
              foreach ($f in Get-ChildItem -LiteralPath $tmp -File) { $held.Add([System.IO.File]::Open($f.FullName, 'Open', 'Read', 'Read')) }
            }
            "signs: $($counts -join ',') not written: $($said.Count)"
            # With a sign the .git is the one that a run began.
            & $clear clear 2147480012
            "begun: $(Test-Path -LiteralPath "$ws/.git")"
            foreach ($file in $held) { $file.Dispose() }
            Remove-Item -LiteralPath $tmp -Recurse -Force
            """
        self.assertEqual(
            self.run_with_stand_ins(("Read-PrefetchSign", "Write-PrefetchSign"), stand_ins, clear.group(1)).splitlines(),
            ["kept: True", "signs: 1,2,3,4 not written: 0", "begun: False"],
        )

    def test_a_failed_evidence_command_does_not_fail_a_good_second_try(self) -> None:
        # r28: the first try ends with an error and `ss` fails while its evidence is read. Its exit code must
        # not become the one of the run: the last `git checkout` is called directly and sets its own.
        serve_second = """
            import pathlib, subprocess, sys
            failed = pathlib.Path(__file__).parent / "failed"
            if not failed.exists():
                failed.touch()
                sys.exit(1)
            sys.exit(subprocess.call(["git", "upload-pack", sys.argv[-1]]))
            """
        linux = "    if ($IsLinux) {\n      # One line for each connection;"
        written = prefetch_script

        def with_a_broken_ss(workflow_text: str) -> str:
            script = written(workflow_text)
            self.assertEqual(script.count(linux), 1)
            # On every system: the Linux branch, and an `ss` that is a program and ends with an error.
            return "function ss { git --no-such-option }\n" + script.replace(linux, linux.replace("$IsLinux", "$true"))

        with (
            tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp,
            patch(f"{__name__}.prefetch_script", with_a_broken_ss),
        ):
            root = Path(tmp).resolve()
            code, output, workspace = self.run_prefetch_like_the_runner(root, serve_second)
            self.assertRegex(
                output, r"(?s)try 1 failed with code [1-9].*evidence: tcp incomplete: .*non-zero exit code.*try 2 fetched in "
            )
            self.assertEqual(code, 0, output)
            self.assert_prefetched(root, workspace)

    def test_the_prefetch_parent_stops_only_a_silent_run_and_starts_at_most_one_more(self) -> None:
        # The parent's own text on a fake clock. The first plan is run 1, the second one run 2: how long it
        # lasts, its exit code, how long `clear` takes, its exit code, when the run dies after `clear` began, and
        # the times of its signs of life.
        script = prefetch_script((ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8"))
        parent = prefetch_parent(script)
        self.assertTrue(parent, "the script has no part that bounds a run")
        broken = {
            "right": ("", ""),
            "no look at a run that survives": (" -or -not $run.WaitForExit(10000)", ""),
            "no look at the code of clear": (" -or $clear.ExitCode -ne 0", ""),
            "a longer wait for clear": ("WaitForExit(60000)", "WaitForExit(61000)"),
            "a run that failed is repeated": ("if ($run.HasExited) {", "if ($run.HasExited -and $run.ExitCode -eq 0) {"),
            "its code is not read": ("if ($run.ExitCode -ne 0)", "if ($false)"),
            "no line for more than 65 s": ("/ 60) -gt $told", "/ 300) -gt $told"),
            "stopped one wait too early": ("$quiet -ge $silent", "$quiet + $poll -ge $silent"),
            "stopped one wait too late": ("$quiet -ge $silent", "$quiet -gt $silent"),
            "stopped by its age": ("$quiet -ge $silent", "$clock.Elapsed.TotalSeconds -ge 600"),
            "a sign that does not count": ("$quiet = 0 } else", "$quiet += $poll } else"),
            "called stopped before the attempt": ("; now trying to stop it", " and is stopped"),
            "a third run": ("in 1, 2)", "in 1, 2, 3)"),
            "a run that is left alive": ("$p.Kill()", "$null"),
        }
        for name, (old, _) in list(broken.items())[1:]:
            with self.subTest(change=name):
                self.assertEqual(parent.count(old), 1, old)
        bodies = "\n".join(f"'{name}' = {{\n{parent.replace(*change) if change[0] else parent}}}" for name, change in broken.items())
        stand_ins = """
            $ErrorActionPreference = 'Stop'
            $never = [double]::PositiveInfinity
            class Child {
              static [double]$Now = 0
              [int]$Id; [int]$Handle = 1; [string]$Part; [double]$EndsAt; [int]$ExitCode; [bool]$Stubborn; [int]$Kills
              [double]$Began = [Child]::Now; [double[]]$Signs = @()
              [bool]WaitForExit([int]$Ms) {
                if ($Ms -le 0) { throw "a wait of $Ms ms" }
                [Child]::Now = [Math]::Max([Child]::Now, [Math]::Min([Child]::Now + $Ms / 1000, $this.EndsAt))
                return $this.EndsAt -le [Child]::Now
              }
              [void]Kill() { $this.Kills++; if ($this.Stubborn) { throw 'not allowed' } }
            }
            Update-TypeData -TypeName Child -MemberType ScriptProperty -MemberName HasExited -Value { $this.EndsAt -le [Child]::Now }
            $clock = [pscustomobject]@{ Zero = 0.0 }
            $clock | Add-Member ScriptMethod Restart { $this.Zero = [Child]::Now }
            $clock | Add-Member ScriptProperty Elapsed { [timespan]::FromSeconds([Child]::Now - $this.Zero) }
            $form = '^-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "\\$ErrorActionPreference = ''Stop''; ' +
              '\\$PSNativeCommandUseErrorActionPreference = \\$true; \\. ''' + [regex]::Escape($PSCommandPath) + ''' (?<part>run|clear) ?(?<id>[0-9]*)"$'
            function Start-Process([string]$FilePath, [string]$ArgumentList, [switch]$NoNewWindow, [switch]$PassThru) {
              if ($FilePath -ne 'pwsh' -or $ArgumentList -notmatch $form -or -not $NoNewWindow -or -not $PassThru) { throw "started $FilePath $ArgumentList" }
              $child = [Child]@{ Id = 100 + $children.Count; Part = $Matches.part }
              $runs = @($children | Where-Object Part -eq 'run')
              if ($child.Part -eq 'run') {
                if (@($children | Where-Object HasExited -eq $false).Count) { throw 'a run beside a live process' }
                if ($runs.Count -ge 2) { throw 'a third run' }
                $p = $plan[$runs.Count]
                $child.EndsAt = [Child]::Now + $p[0]; $child.ExitCode = $p[1]; $child.Stubborn = $p[4] -eq $never
                $child.Signs = @($p[5] | Where-Object { $_ -le $p[0] })
              } else {
                $p = $plan[$runs.Count - 1]; $run = $runs[-1]
                if ([int]$Matches.id -ne $run.Id) { throw "clears $($Matches.id), not $($run.Id)" }
                # Whatever the waits of the parent: the run was silent for its limit, and for one wait more at most.
                $last = 0.0
                foreach ($at in $run.Signs) { if ($run.Began + $at -le [Child]::Now) { $last = $at } }
                $still = [Child]::Now - $run.Began - $last
                if ($still -lt $limit - 1e-6 -or $still -gt $limit + $poll + 1e-6) { throw "stopped $still s after its last sign" }
                $child.EndsAt = [Child]::Now + $p[2]; $child.ExitCode = $p[3]
                $run.EndsAt = [Math]::Min($run.EndsAt, [Child]::Now + $p[4])
              }
              $children.Add($child)
              return $child
            }
            # The number of signs of all runs up to now.
            function Read-PrefetchSign {
              $number = 0
              foreach ($child in $children) { foreach ($at in $child.Signs) { if ($child.Began + $at -le [Child]::Now) { $number++ } } }
              return $number
            }
            function Write-Host([string]$Text) {
              $said.Add(@([Child]::Now, $Text))
              # "Stopped" is said only of a run that has ended and was cleared.
              if ($Text -match 'is stopped') {
                $ended = @($children | Select-Object -Last 2)
                if ($ended[1].Part -ne 'clear' -or -not $ended[1].HasExited -or $ended[1].ExitCode -ne 0 -or -not $ended[0].HasExited) { throw "said too early: $Text" }
              }
            }
            $parents = [ordered]@{
            BODY
            }
            function Test-Point([scriptblock]$Parent, [double]$limit, [double]$poll, $Plan) {
              # What the rules want, from the plan alone. A sign counts from the end of the wait that it falls in.
              $want = 'both runs silent'; $started = 0; $most = 0.0
              foreach ($p in $Plan) {
                $started++; $cut = $limit
                foreach ($at in $p[5]) {
                  $read = [Math]::Ceiling($at / $poll) * $poll
                  if ($read -gt $cut) { break }
                  $cut = $read + $limit
                }
                $most += $cut + 70
                if ($p[0] -le $cut) { $want = "ended $($p[1])"; break }
                $dead = [Math]::Min($p[0] - $cut, $p[4])
                if ($p[2] -gt 60 -or $p[3] -ne 0 -or $dead -gt $p[2] + 10) { $want = 'not cleared'; break }
              }
              $env:PREFETCH_SILENT_SECONDS = "$limit"
              $children = [System.Collections.Generic.List[object]]::new(); $said = [System.Collections.Generic.List[object]]::new()
              [Child]::Now = 0
              try { $null = & $Parent; $got = 'ended 0' } catch {
                $got = switch -Regex ("$_") {
                  'run [12] ended with code ([0-9]+)$' { "ended $($Matches[1])" }
                  'stopping run [12] or deleting its .git failed; no other run starts$' { 'not cleared' }
                  'both runs gave no sign of life for [0-9]+ s$' { 'both runs silent' }
                  default { $_ }
                }
              }
              if ($got -ne $want) { return "got $got, want $want" }
              if (@($children | Where-Object Part -eq 'run').Count -ne $started) { return 'another number of runs' }
              if ([Child]::Now -gt $most + 0.01) { return "took $([Child]::Now) s" }
              # At most 60 s and one wait between two lines while a run lasts; none is due while `clear` works.
              for ($i = 0; $i -lt $said.Count; $i++) {
                $next = if ($i + 1 -lt $said.Count) { $said[$i + 1][0] } else { [Child]::Now }
                if ($said[$i][1] -notmatch 'now trying to stop it$' -and $next - $said[$i][0] -gt 60.01 + $poll) { return "no line for $($next - $said[$i][0]) s" }
              }
              $last = @($children | Select-Object -Last 2)
              if ($got -eq 'not cleared' -and (($last.Kills -join ',') -ne '1,1')) { return "killed $($last.Kills -join ',')" }
            }
            # Signs of life each $Every s, from $From to $Until.
            function Get-Signs([double]$Every, [double]$Until, [double]$From = 0) { for ($at = $From; $at -le $Until; $at += $Every) { $at } }
            $good = @(1.0, 0, 0.5, 0, 0.0, @())
            $silentRun = @($never, 0, 0.5, 0, 0.0, @())
            $points = @(
              # 1. No sign at all. It ends by itself, up to the limit for silence, or it is stopped.
              foreach ($limit in 20, 60, 180) {
                foreach ($lasts in 0.5, ($limit / 2), ($limit - 0.5), $limit) { foreach ($code in 0, 1, 137) {
                  , @($limit, 5, @(@($lasts, $code, 0.5, 0, 0.0, @()), $good))
                  , @($limit, 5, @($silentRun, @($lasts, $code, 0.5, 0, 0.0, @())))
                } }
                foreach ($lasts in ($limit + 0.5), $never) { foreach ($clear in 0.5, 59.5, 60, 60.5, $never) { foreach ($code in 0, 1) {
                  foreach ($dies in 0, 5, 10.5, 69.5, 70, 70.5, $never) {
                    $over = @($lasts, 0, $clear, $code, $dies, @())
                    , @($limit, 5, @($over, $good))
                    , @($limit, 5, @($silentRun, $over))
                  }
                } } }
              }
              # 2. Two signs, and the time between them on both sides of the limit, from every part of a wait.
              foreach ($poll in 1, 4, 5) { foreach ($limit in 20, 180) { foreach ($part in 0, 0.1, 0.5, 0.9, 1) {
                foreach ($gap in @(0.1, ($limit / 2)) + @(-8..8 | ForEach-Object { $limit + $_ * $poll / 4 }) + @(($limit - 0.1), ($limit + 0.1))) {
                  $first = 3 * $poll + $part * $poll
                  , @($limit, $poll, @(@(($first + $gap + 2), 0, 0.5, 0, 0.0, @($first, ($first + $gap))), $good))
                }
              } } }
              # 3. A fetch that moves is never stopped, however long it lasts: 1015 s passed on master.
              foreach ($every in 1, 6, 30, 37, 175) { foreach ($lasts in 599, 601, 1015, 1400) {
                , @(180, 5, @(@($lasts, 0, 0.5, 0, 0.0, @(Get-Signs $every $lasts)), $good))
                if ($lasts -le 1015) { , @(180, 5, @($silentRun, @($lasts, 0, 0.5, 0, 0.0, @(Get-Signs $every $lasts)))) }
              } }
              # 4. It gives signs for a while and then stands still.
              foreach ($until in 30, 299, 601) { , @(180, 5, @(@($never, 0, 0.5, 0, 0.0, @(Get-Signs 6 $until)), $good)) }
            )
            foreach ($name in $parents.Keys) {
              $wrong = [System.Collections.Generic.List[string]]::new(); $seen = 0
              foreach ($point in $points) {
                $seen++
                $fault = Test-Point $parents[$name] $point[0] $point[1] $point[2]
                if ($fault) { $wrong.Add("$($point | ConvertTo-Json -Compress -Depth 5): $fault") }
                if ($fault -and $name -ne 'right') { break }
              }
              if ($name -eq 'right') { "right points=$seen wrong=$($wrong.Count) $($wrong | Select-Object -First 3)".Trim() } else { "$name wrong=$($wrong.Count)" }
            }
            """
        output = self.run_with_stand_ins((), stand_ins, bodies)
        self.assertEqual(
            output.splitlines(),
            ["right points=1580 wrong=0", *(f"{name} wrong=1" for name in list(broken)[1:])],
        )

    def test_the_prefetch_step_says_each_minute_what_a_moving_fetch_does(self) -> None:
        # The script's own loop on a fake clock, with a fetch that moves at every look. When only the parent
        # still writes lines, the script stood still; when both do, these numbers show what moved.
        script = prefetch_script((ROOT / ".github" / "workflows" / "tests.yml").read_text(encoding="utf-8"))
        stand_ins = """
            $ErrorActionPreference = 'Stop'
            class Busy {
              static [double]$Now = 0
              [int]$Id = 7; [int]$Handle = 1; [double]$Began; [double]$EndsAt; [int]$ExitCode
              [bool]WaitForExit([int]$Ms) {
                [Busy]::Now = [Math]::Max([Busy]::Now, [Math]::Min([Busy]::Now + $Ms / 1000, $this.EndsAt))
                return $this.EndsAt -le [Busy]::Now
              }
            }
            Update-TypeData -TypeName Busy -MemberType ScriptProperty -MemberName HasExited -Value { $this.EndsAt -le [Busy]::Now }
            $clock = [pscustomobject]@{ Zero = 0.0 }
            $clock | Add-Member ScriptMethod Restart { $this.Zero = [Busy]::Now }
            $clock | Add-Member ScriptProperty Elapsed { [timespan]::FromSeconds([Busy]::Now - $this.Zero) }
            function Start-Process { [Busy]@{ Began = [Busy]::Now; EndsAt = [Busy]::Now + $lasts; ExitCode = $(if ($try -eq 1) { 128 } else { 0 }) } }
            function Start-Sleep([double]$Seconds, [double]$Milliseconds) { [Busy]::Now += $Seconds + $Milliseconds / 1000 }
            function Get-PrefetchLook {
              $age = [Busy]::Now - $git.Began; [Busy]::Now += $lookTime
              @{ Mark = "$([long](1000 * $age))/5/7"; Cpu = 10 * $age }
            }
            function Get-PrefetchTree { }
            function Write-PrefetchEvidence { }
            function Write-PrefetchSign { }
            function Get-ChildItem { }
            function git { }
            function Write-Host([string]$Text) { $log.Add($Text) }
            $ws = $tmp = $objects = [System.IO.Path]::GetTempPath()
            $stall = 120; $poll = 5; $pause = 15; $tries = 3; $tree = @{}
            $loop = {
            BODY
            }
            $points = 0; $lines = 0; $wrong = [System.Collections.Generic.List[string]]::new()
            foreach ($lookTime in 0, 1, 7, 61) { foreach ($lasts in 30, 60, 61, 65.5, 121, 299, 601, 1499) {
              $points++; $log = [System.Collections.Generic.List[string]]::new()
              . $loop
              # The first look that begins in each full minute, in both tries: the first one fails, the second is good.
              $due = @(); $minute = 0
              for ($at = $lookTime + $poll; $at -lt $lasts; $at += $poll + $lookTime) {
                if ([Math]::Floor($at / 60) -gt $minute) {
                  $minute = [Math]::Floor($at / 60)
                  $due += "is $at s old: bytes/text bytes/pids $(1000 * $at)/5/7, cpu_ms $(10 * $at), quiet for 0 s"
                }
              }
              $want = @(foreach ($n in 1, 2) { foreach ($text in $due) { "checkout prefetch: try $n $text" } })
              $got = @($log | Where-Object { $_ -match ' s old: ' })
              $lines += $got.Count
              if (($got -join '|') -cne ($want -join '|')) { $wrong.Add("lasts $lasts, look ${lookTime}: got $($got -join '|'), want $($want -join '|')") }
              foreach ($n in 1, 2) {
                foreach ($text in "try $n starts", "try $n runs as pid 7, the first look is done") {
                  if (@($log | Where-Object { $_ -ceq "checkout prefetch: $text" }).Count -ne 1) { $wrong.Add("lasts $lasts, look ${lookTime}: not once: $text") }
                }
              }
            } }
            "points=$points lines=$lines wrong=$($wrong.Count) $($wrong | Select-Object -First 2)".Trim()
            """
        output = self.run_with_stand_ins(
            ("Step-PrefetchQuiet", "Stop-PrefetchTree"), stand_ins, script[script.index("$done = $false") :]
        )
        self.assertEqual(output, "points=32 lines=324 wrong=0")

    def run_prefetch_like_the_runner(
        self, root: Path, upload_pack: str = "", first_look: str = "", **changes: str
    ) -> tuple[int, str, Path]:
        """run_prefetch with the first and the last line that the hosted runner puts around a pwsh script."""
        real = prefetch_script

        def written(workflow_text: str) -> str:
            script = real(workflow_text)
            line = "function Get-PrefetchLook([string]$ErrFile) {\n"
            self.assertEqual(script.count(line), 1)
            return (
                "$ErrorActionPreference = 'stop'\n"
                + script.replace(line, line + first_look)
                + "\nif ((Test-Path -LiteralPath variable:\\LASTEXITCODE)) { exit $LASTEXITCODE }\n"
            )

        with patch(f"{__name__}.prefetch_script", written):
            return self.run_prefetch(root, upload_pack, **changes)

    def test_the_prefetch_step_recovers_when_the_first_run_stands_still(self) -> None:
        # The first look of the first run does not come back within the limit, whatever git does.
        hang = (
            "  if (-not (Test-Path -LiteralPath \"$tmp/hung\")) {\n"
            "    $null = New-Item -Path \"$tmp/hung\" -ItemType File\n"
            "    Start-Sleep -Seconds 60\n"
            "  }\n"
        )
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
            root = Path(tmp).resolve()
            code, output, workspace = self.run_prefetch_like_the_runner(root, first_look=hang, PREFETCH_SILENT_SECONDS="20")
            self.assertEqual(code, 0, output)
            self.assertRegex(
                output,
                r"(?s)run 1 starts; .*try 1 starts.*run 1 gave no sign of life for 20 s; now trying to stop it"
                r".*run 1 is stopped; a \.git that it began is deleted.*run 2 starts; .*try 1 fetched in ",
            )
            self.assertNotIn("run 2 gave no sign of life", output)
            self.assert_prefetched(root, workspace)

    def test_the_prefetch_step_stops_both_runs_when_both_stand_still(self) -> None:
        # No look comes back, while the server works: it holds a connection to this test and writes a little
        # text for 45 s. Were it to end by itself, it would say so over the connection.
        talk = """
            import socket, sys, time
            held = socket.create_connection(("127.0.0.1", PORT))
            for _ in range(450):
                print("busy", file=sys.stderr, flush=True)
                time.sleep(0.1)
            held.sendall(b"x")
            sys.exit(1)
            """
        with (
            tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp,
            socket.create_server(("127.0.0.1", 0)) as listener,
        ):
            code, output, _ = self.run_prefetch_like_the_runner(
                Path(tmp).resolve(),
                talk.replace("PORT", str(listener.getsockname()[1])),
                first_look="  Start-Sleep -Seconds 60\n",
                PREFETCH_SILENT_SECONDS="3",
            )
            self.assertNotEqual(code, 0, output)
            self.assertNotIn("::warning::", output)
            for run in (1, 2):
                self.assertRegex(
                    output,
                    rf"(?s)run {run} gave no sign of life for 3 s; now trying to stop it.*run {run} is stopped; a \.git that it began",
                )
            self.assertIn("both runs gave no sign of life for 3 s", output)
            # On a slow machine a run can be stopped before its server is up.
            listener.settimeout(1)
            servers = 0
            while True:
                try:
                    held = listener.accept()[0]
                except TimeoutError:
                    break
                servers += 1
                with held:
                    held.settimeout(10)
                    try:
                        self.assertEqual(held.recv(1), b"", "a server of a stopped run ended by itself")
                    except ConnectionResetError:
                        pass  # it was stopped
            self.assertLessEqual(servers, PREFETCH_RUNS)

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
        with self.assertRaises(HygieneError):
            run_apply(
                repo,
                candidate_id=candidate["id"],
                action_id="repo_hygiene_prune_old_runs",
            )
        (old_run / "extra.txt").write_text("changed\n", encoding="utf-8")
        with self.assertRaises(HygieneError):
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

    def test_generated_report_apply_ignores_the_clock_and_refuses_real_changes(self) -> None:
        # Resolved: the patched open and scandir below compare paths, and TEMP can be an 8.3 short name.
        repo = self.init_repo().resolve()
        config_path = repo / "tools" / "repo-hygiene" / "hygiene.config.json"
        config = json.loads(config_path.read_text(encoding="utf-8"))
        config["thresholds"].update(generated_run_retention_days=0, generated_run_keep_latest=0)
        config_path.write_text(json.dumps(config), encoding="utf-8")
        old_run = repo / ".claude-state" / "repo-hygiene" / "runs" / "old-run"
        report = old_run / "sub" / "facts.json"
        stamp = time.time_ns() - 3600 * 10**9

        def put_times_back(*paths: Path) -> None:
            for path in paths:
                os.utime(path, ns=(stamp, stamp))

        def listed() -> dict:
            shutil.rmtree(old_run, ignore_errors=True)
            report.parent.mkdir(parents=True)
            report.write_bytes(b"old\n")
            (report.parent / "z.json").write_bytes(b"z\n")
            put_times_back(report, report.parent / "z.json", report.parent, old_run)
            with patch("time.time", return_value=stamp / 1e9 + 43.0):
                found = run_scan(repo)["plan"]["candidates"]
            return next(c for c in found if c.get("path") == str(old_run.resolve()))

        def apply(candidate: dict, candidate_id: str = "") -> dict:
            # 0.4 s later the age rounded to three places has moved from 0.000 to 0.001 days.
            with patch("time.time", return_value=stamp / 1e9 + 43.4):
                return run_apply(
                    repo,
                    candidate_id=candidate_id or candidate["id"],
                    action_id="repo_hygiene_prune_old_runs",
                    expected_evidence_hash=candidate["evidence_hash"],
                )

        def another_file() -> None:
            twin = repo / "twin.json"
            twin.write_bytes(b"new\n")
            put_times_back(twin)
            os.replace(twin, report)

        changes = {
            "same-size content": lambda: (report.write_bytes(b"new\n"), put_times_back(report)),
            "size": lambda: (report.write_bytes(b"longer\n"), put_times_back(report)),
            "file mtime": lambda: os.utime(report, ns=(stamp, stamp - 10**9)),
            "report mtime": lambda: os.utime(old_run, ns=(stamp, stamp - 10**9)),
            "another file at the same path": another_file,
        }
        for label, change in changes.items():
            with self.subTest(change=label):
                candidate = listed()
                change()
                if label != "report mtime":
                    put_times_back(report.parent, old_run)
                with self.assertRaisesRegex(HygieneError, "evidence hash changed before apply"):
                    apply(candidate)
        def denied(real, blocked: Path):
            def call(target, *args, **kwargs):
                if Path(target) == blocked:
                    raise PermissionError(str(blocked))
                return real(target, *args, **kwargs)

            return call

        # A report with a part that cannot be read is not offered for pruning.
        for owner, name, blocked in ((Path, "open", report), (os, "scandir", report.parent)):
            with self.subTest(unreadable=name):
                listed()
                with patch.object(owner, name, denied(getattr(owner, name), blocked)):
                    found = run_scan(repo)["plan"]["candidates"]
                self.assertNotIn(str(old_run.resolve()), [c.get("path") for c in found])
        with self.subTest("no whole-file read"), patch.object(Path, "read_bytes", side_effect=MemoryError):
            listed()

        real_open = Path.open
        # Apply reads z.json twice: for its plan (1) and for the final digest (2). facts.json is already read by then.
        for reading, written in ((1, report), (2, report), (2, report.parent / "late.json")):
            seen = []

            def write_while_reading_the_next(target, *args, **kwargs):
                if target == report.parent / "z.json":
                    seen.append(target)
                    if len(seen) == reading:
                        written.write_bytes(b"new\n")
                return real_open(target, *args, **kwargs)

            with self.subTest(written=written.name, reading=reading):
                candidate = listed()
                # A write under the plan's digest drops the candidate; one under the final digest changes the hash.
                refusal = "candidate not found" if reading == 1 else "evidence hash changed before apply"
                with patch.object(Path, "open", write_while_reading_the_next):
                    with self.assertRaisesRegex(HygieneError, refusal):
                        apply(candidate)
        with self.subTest("an unreadable report never matches"):
            listed()
            unread = {"path": str(old_run), "evidence": {"files_digest": None}}
            with patch.object(Path, "open", denied(Path.open, report)):
                with self.assertRaisesRegex(HygieneError, "evidence hash changed before apply"):
                    apply_generated_prune(repo, load_config(repo), unread)
        candidate = listed()
        with self.assertRaisesRegex(HygieneError, "candidate not found"):
            apply(candidate, "generated-report:none")
        self.assertEqual(apply(candidate)["result"]["status"], "applied")
        self.assertFalse(old_run.exists())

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
