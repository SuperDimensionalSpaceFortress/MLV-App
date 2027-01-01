"""Offline mirror of the pipeline_tests shard plan and part assignment in tests.yml.

The `Windows Product Oracles part N/5` jobs each run the step `Run pipeline_tests --check-golden
(bounded shards)`. The step discovers every gtest name, cuts the sorted names into windows of
`$testsPerShard`, runs the heavy fixture renders alone, and gives each part a share of those shards by
a longest-first greedy assignment seeded with the other work the part carries. The weights that
assignment uses are the measured per-test wall times in `tools/testing/pipeline_test_weights.json`.

This module repeats that discovery and assignment so a unit test can price every part without a hosted
runner (CI-FLAKE-PRODUCT-ORACLES-PART1-CHECK-GOLDEN-CAP-1: part 1/3 was cancelled at the 60-minute job
cap three times in 48 hours because its seed said 200 s of other work when it was about 1,000 s).
`test_ci_pipeline_part_budget.py` pins the workflow text to the constants used here, so the two cannot
drift apart silently.
"""

from __future__ import annotations

import json
import re
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
WEIGHTS_PATH = REPO_ROOT / "tools" / "testing" / "pipeline_test_weights.json"
PIPELINE_TESTS_DIR = REPO_ROOT / "tests" / "pipeline"
WORKFLOW_PATH = REPO_ROOT / ".github" / "workflows" / "tests.yml"

TEST_DECLARATION = re.compile(r"TEST(?:_[FP])?\(\s*([A-Za-z0-9_]+)\s*,\s*([A-Za-z0-9_]+)")


def _powershell_sort_key(name: str) -> tuple[tuple[int, ...], tuple[int, ...]]:
    """Order of `Sort-Object -CaseSensitive -Culture en-US` on a gtest name, whatever the runner's own culture is.

    Letters are compared without case first. Names hold only letters, digits, `_` and `.`. Punctuation sorts before digits, digits before
    letters, `_` before `.`, and a lowercase letter before the same uppercase letter on a tie.
    """
    primary: list[int] = []
    tertiary: list[int] = []
    for char in name:
        if char == "_":
            primary.append(0)
        elif char == ".":
            primary.append(1)
        elif char.isdigit():
            primary.append(2 + int(char))
        else:
            primary.append(100 + ord(char.lower()))
        tertiary.append(1 if char.isupper() else 0)
    return tuple(primary), tuple(tertiary)


def discover_test_names(tests_dir: Path = PIPELINE_TESTS_DIR) -> list[str]:
    names: set[str] = set()
    for source in tests_dir.glob("*.cpp"):
        text = source.read_text(encoding="utf-8", errors="replace")
        for match in TEST_DECLARATION.finditer(text):
            names.add(f"{match.group(1).strip()}.{match.group(2).strip()}")
    ordered = sorted(names, key=_powershell_sort_key)
    seen: dict[str, str] = {}
    for name in ordered:  # names are ASCII, so upper() compares them as the workflow's StringComparer.OrdinalIgnoreCase does
        first = seen.setdefault(name.upper(), name)
        if first != name:
            raise ValueError(f"pipeline test names differ only by letter case: {first} and {name}")
    return ordered


@dataclass(frozen=True)
class Shard:
    name: str
    tests: tuple[str, ...]
    index: int

    @property
    def filter(self) -> str:
        return ":".join(self.tests)


# A weight above the 3,600,000 ms job cap is a typo, and one past Int64 is a PowerShell `[long]`
# conversion error in the workflow that this loader would otherwise accept.
MAX_MILLIS = 3_600_000


def _is_whole(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def load_weights_from_text(text: str) -> dict:
    """Parse the weight table; every number is a whole millisecond, as `[long]` reads it in the workflow."""
    data = json.loads(text)
    if data.get("schema") != 1 or data.get("unit") != "milliseconds":
        raise ValueError("pipeline test weights: unexpected schema or unit")
    if not isinstance(data.get("testMillis"), dict) or not isinstance(data.get("partSeedMillis"), list):
        raise ValueError("pipeline test weights: testMillis must be an object and partSeedMillis a list")
    numbers = [data.get("defaultTestMillis"), *data.get("partSeedMillis", []), *data.get("testMillis", {}).values()]
    if not data.get("partSeedMillis") or not all(_is_whole(number) and 0 <= number <= MAX_MILLIS for number in numbers):
        raise ValueError(
            f"pipeline test weights: every weight and seed must be a whole number of milliseconds from 0 to {MAX_MILLIS}"
        )
    return data


def load_weights(path: Path = WEIGHTS_PATH) -> dict:
    return load_weights_from_text(path.read_text(encoding="utf-8"))


def build_shards(test_names: list[str], tests_per_shard: int, solo_pattern: str) -> list[Shard]:
    # The workflow matches with `-cmatch` / `-cnotmatch`: a gtest name is case-sensitive (the executable selects by exact
    # case), so a test spelled `rawlevelspipeline.P5_...` is not the solo `RawLevelsPipeline.P5_...`; so is this.
    solo = re.compile(solo_pattern)
    shards: list[Shard] = []
    for offset in range(0, len(test_names), tests_per_shard):
        window = test_names[offset : offset + tests_per_shard]
        window_index = offset // tests_per_shard
        shared = [name for name in window if not solo.search(name)]
        if shared:
            shards.append(Shard(f"exact-{window_index:02d}", tuple(shared), len(shards)))
        for position, name in enumerate(name for name in window if solo.search(name)):
            shards.append(Shard(f"exact-{window_index:02d}-solo{position + 1}", (name,), len(shards)))
    return shards


def shard_millis(shard: Shard, weights: dict) -> int:
    table = weights["testMillis"]
    default = weights["defaultTestMillis"]
    return sum(table.get(name, default) for name in shard.tests)


def _job_lines(part_job: str) -> list[str]:
    """The job's non-blank lines, unstripped (indentation is how YAML nests), CR dropped."""
    return [line.rstrip("\r") for line in part_job.replace("\r\n", "\n").split("\n") if line.strip()]


def _is_comment(line: str) -> bool:
    return line.lstrip().startswith("#")


def strategy_block(part_job: str) -> list[str]:
    """The `strategy:` key of the part job and everything nested under it, stripped, comments dropped.

    PRODUCT-ORACLES-PART-TIMEOUT-HEADROOM-1 adversary A1: an `exclude:`, `include:` or second axis
    there dispatches a different set of jobs than `$partCount` splits the shards over. A YAML comment
    ends nothing, at any indentation (adversary pass 2 A1): the block ends at the first code line
    indented 4 spaces or less.
    """
    lines = _job_lines(part_job)
    starts = [i for i, line in enumerate(lines) if line == "    strategy:"]
    if len(starts) != 1:
        return [f"MISSING: {len(starts)} strategy keys"]
    block = ["strategy:"]
    for line in lines[starts[0] + 1 :]:
        if _is_comment(line):
            continue
        if not line.startswith("     "):
            break
        block.append(line.strip())
    return block


# The steps that run once per workflow run, and the one part each runs on. Parts 3 and up carry no
# such work, which is what lets them share part 3's measured seed in pipeline_test_weights.json.
ONCE_PER_RUN_OWNERS: dict[str, int] = {
    "Test screenshot fresh-render provenance gate": 1,
    "Test color-artifact scan capture-invalid contract": 1,
    "Build console_tests": 1,
    "Run console_tests --check-golden": 1,
    "Display parity (software GL required, never skipped)": 2,
}
OWNER_IF = "if: needs.protected-check-route.outputs.product == 'true' && matrix.part == {owner}"
_OWNER_IF_SHAPE = re.compile(re.escape(OWNER_IF).replace(r"\{owner\}", r"([0-9]+)"))
# A context that tells one part from another. Actions expressions ignore case and also take
# `matrix['part']` and `strategy.job-index` (adversary pass 2 A3), so any whole word `matrix` or
# `strategy`, in any case and any line (comments and block scalars too), is a part reference.
PART_REFERENCE = re.compile(r"(?i)\b(matrix|strategy)\b")
STEP_IF_INDENT = "        if: "
PIPELINE_STEP = "Run pipeline_tests --check-golden (bounded shards)"
UPLOAD_STEP = "Upload pipeline crash forensics"
# Every line of the part job, other than an owner step's `if:`, that may reference the part, each at
# ONE structural YAML position (adversary pass 3 A2: a copy in an unused env block scalar satisfied a
# match anywhere while the real names lost the part). (where, exact line with its indentation):
#   "job"      - the line right under the job id (the check name);
#   "runner"   - the job's own `runs-on:` key (CI-MQ-SELF-HOSTED-PYTHON-SETUP-1 r6: the part number decides which
#                machine a part runs on, not which work it does; test_repo_hygiene evaluates it for every part);
#   "strategy" - the `strategy:` key and its `matrix:` key (strategy_block pins their contents);
#   "pipeline" - a top-level statement of the pipeline step's run block: the raw part text and the
#                dispatch guard (adversary pass 3 A3: '04' or 4.4 cast to [int] 4, so the raw text is
#                compared with the job's own index + 1 before any cast; its `if ($part -eq 2)` legs are
#                pinned by the step-body test);
#   "upload"   - a direct key of the upload step's `with:` mapping (the artifact name).
OTHER_PART_REFERENCE_LINES: tuple[tuple[str, str], ...] = (
    ("job", "    name: Windows Product Oracles part ${{ matrix.part }}/{count}"),
    (
        "runner",
        "    runs-on: ${{ github.event_name == 'merge_group' && vars.CI_MQ_SELF_HOSTED == 'on' && matrix.part != 1 && "
        "fromJSON('[\"self-hosted\",\"Windows\",\"X64\",\"mlv-win-fast\"]') || 'windows-latest' }}",
    ),
    ("strategy", "    strategy:"),
    ("strategy", "      matrix:"),
    ("pipeline", "          $partText = '${{ matrix.part }}'"),
    (
        "pipeline",
        "          if ($partText -cnotmatch '^[1-9][0-9]*\\z' -or $partText -cne [string](1 + [int]'${{ strategy.job-index }}') "
        "-or [int]'${{ strategy.job-total }}' -ne $partCount -or [int]$partText -gt $partCount) { throw \"the part matrix "
        "dispatched ${{ strategy.job-total }} jobs and job ${{ strategy.job-index }} carries part '$partText', but the "
        "shard plan runs parts 1..$partCount, one per job in order\" }",
    ),
    ("upload", "          name: windows-product-oracles-pipeline-crash-forensics-part-${{ matrix.part }}"),
)

# The distinctive work of each once-per-run step: text that must occur in exactly one code line of
# the whole job, inside that step (adversary pass 3 A1: a copy of the parity step under a quoted name
# and an ungated `if:` ran parity on every part). Compared lowercased with `/` read as `\`, since
# Windows paths and environment names ignore case and either slash runs the same script.
ONCE_PER_RUN_WORK: dict[str, tuple[str, ...]] = {
    "Test screenshot fresh-render provenance gate": ("profiling\\test-gui-smoke-screenshot-provenance.ps1",),
    "Test color-artifact scan capture-invalid contract": ("profiling\\test-gui-smoke-color-artifact-scan.ps1",),
    "Build console_tests": ("console\\console_tests.pro",),
    "Run console_tests --check-golden": ("console_tests.exe",),
    "Display parity (software GL required, never skipped)": (
        "mlvapp_require_display_parity_gl",
        "gpupreviewprocessing.engineanchored*",
    ),
}


def _yaml_scalar(text: str) -> str:
    """The value of a one-line YAML scalar: quotes removed and escapes read, a plain scalar's ` #` comment dropped.

    Adversary pass 3 A1: `- name: "Display parity ..."` is the same step name as the plain spelling.
    A double-quoted value whose escapes JSON cannot read is returned with its quotes, so it matches no
    owner name; ONCE_PER_RUN_WORK still catches the copy by its work.
    """
    text = text.strip()
    # A quoted scalar may be followed by a comment (adversary pass 4 A2: `"Test ..." # duplicate`).
    double = re.fullmatch(r'("(?:[^"\\]|\\.)*")(?:\s+#.*)?', text)
    if double:
        try:
            value = json.loads(double.group(1))
        except ValueError:
            return text
        return value if isinstance(value, str) else text
    single = re.fullmatch(r"'((?:[^']|'')*)'(?:\s+#.*)?", text)
    if single:
        return single.group(1).replace("''", "'")
    if text[:1] in ("'", '"'):
        return text
    comment = re.search(r"\s#", text)
    return text[: comment.start()].rstrip() if comment else text


def _steps(part_job: str) -> list[tuple[str, int, list[str]]]:
    """(step name, index of its first line, its lines) for every step; an unnamed step is `<unnamed N>`."""
    lines = _job_lines(part_job)
    starts = [i for i, line in enumerate(lines) if line.startswith("      - ")]
    steps = []
    for number, start in enumerate(starts):
        end = starts[number + 1] if number + 1 < len(starts) else len(lines)
        body = lines[start:end]
        names = [line[len("      - name: ") :] for line in body[:1] if line.startswith("      - name: ")]
        names += [line[len("        name: ") :] for line in body[1:] if line.startswith("        name: ")]
        steps.append((_yaml_scalar(names[0]) if names else f"<unnamed {number}>", start, body))
    return steps


def _normalized_code(line: str) -> str:
    """Lowercased, `/` read as `\\`, and `\\.\\` and repeated separators collapsed (pass 4 A2: `profiling\\.\\x.ps1`)."""
    text = line.lower().replace("/", "\\")
    previous = None
    while previous != text:
        previous = text
        text = re.sub(r"\\+", r"\\", text).replace("\\.\\", "\\")
    return text


def owned_work_problems(part_job: str) -> list[str]:
    """Each owner step's distinctive work must occur exactly once in the job's code lines, inside that step.

    Occurrences are counted, not lines (pass 4 A2: two invocations joined by `;` on one line).
    """
    lines = _job_lines(part_job)
    owner_span: dict[str, range] = {}
    for name, start, body in _steps(part_job):
        if name in ONCE_PER_RUN_WORK and name not in owner_span:
            owner_span[name] = range(start, start + len(body))
    problems: list[str] = []
    for name, markers in ONCE_PER_RUN_WORK.items():
        for marker in markers:
            counts = {i: _normalized_code(line).count(marker) for i, line in enumerate(lines) if not _is_comment(line)}
            hits = [i for i, count in counts.items() if count]
            span = owner_span.get(name, range(0))
            if sum(counts.values()) != 1 or hits[0] not in span:
                problems.append(f"OWNED WORK {marker!r} of {name!r} occurs {sum(counts.values())} times, owner step span {span}")
    return problems


def _indent(line: str) -> int:
    return len(line) - len(line.lstrip(" "))


def _direct_children(body: list[str], key_index: int, child_indent: int) -> list[int]:
    """Indices in `body` of the direct children of the block key at `key_index`, all at `child_indent`.

    The span runs while lines are indented at least `child_indent`. It is refused (empty) when its first
    line is indented otherwise, or when it ends on a line indented deeper than the key itself (adversary
    pass 4 A1: `with:` children at 9 spaces put a `path: |` scalar's content at the 10-space key depth).
    """
    span = []
    for k in range(key_index + 1, len(body)):
        if _is_comment(body[k]):
            continue  # pass 5 A2: a comment at any depth neither ends the span nor sets its depth
        if _indent(body[k]) < child_indent:
            if _indent(body[k]) > _indent(body[key_index]):
                return []
            break
        span.append(k)
    if not span or _indent(body[span[0]]) != child_indent:
        return []
    return [k for k in span if _indent(body[k]) == child_indent]


def _fixed_line_positions(part_job: str) -> dict[str, list[int]]:
    """Line indices (into _job_lines) at each structural position OTHER_PART_REFERENCE_LINES names."""
    lines = _job_lines(part_job)
    positions: dict[str, list[int]] = {"job": [1] if len(lines) > 1 else [], "strategy": [], "pipeline": [], "upload": []}
    # A line at job-key depth is a key of the job: no block scalar or step of the job reaches that depth.
    positions["runner"] = [i for i, line in enumerate(lines) if line.startswith("    runs-on:")]
    strategy = [i for i, line in enumerate(lines) if line == "    strategy:"]
    if len(strategy) == 1:
        positions["strategy"].append(strategy[0])
        for i in range(strategy[0] + 1, len(lines)):
            if _is_comment(lines[i]):
                continue
            if not lines[i].startswith("     "):
                break
            if lines[i].startswith("      ") and not lines[i].startswith("       "):
                positions["strategy"].append(i)
    steps = _steps(part_job)
    for name, start, body in steps:
        if [step for step, _s, _b in steps].count(name) != 1:
            continue
        if name == PIPELINE_STEP:
            # Only the run block's own top-level statements: a later key's block scalar is not the run body.
            run = [k for k, line in enumerate(body) if line == "        run: |"]
            if len(run) == 1:
                positions["pipeline"] += [start + k for k in _direct_children(body, run[0], 10)]
        elif name == UPLOAD_STEP and sum(line.startswith("        uses: actions/upload-artifact@") for line in body) == 1:
            with_at = [k for k, line in enumerate(body) if line == "        with:"]
            if len(with_at) == 1:
                positions["upload"] += [start + k for k in _direct_children(body, with_at[0], 10)]
    return positions


def _step_if(body: list[str]) -> str | None:
    """The step's own `if:` key, stripped (None when it has none at step-key depth)."""
    for line in body:
        if line.startswith("      - if: "):
            return line[len("      - ") :].strip()
        if line.startswith(STEP_IF_INDENT):
            return line.strip()
    return None


def once_per_run_owners(part_job: str) -> dict[str, int]:
    """Step name -> the part its exact owner `if:` names, for every step whose `if:` references the part.

    A step whose `if:` references the part in any other shape maps to 0; a step name used twice maps
    as `DUPLICATE <name>` (adversary pass 2 A2: a copied step under the same name ran twice).
    """
    owners: dict[str, int] = {}
    seen: list[str] = []
    for name, _start, body in _steps(part_job):
        condition = _step_if(body)
        if name in seen:
            owners[f"DUPLICATE {name}"] = 0
        seen.append(name)
        if condition is None or not PART_REFERENCE.search(condition):
            continue
        match = _OWNER_IF_SHAPE.fullmatch(condition)
        owners[name] = int(match.group(1)) if match else 0
    return owners


def stray_matrix_part_lines(part_job: str, part_count: int) -> list[str]:
    """Lines referencing the part that are neither an owner step's `if:` key nor a fixed line at its position.

    Adversary A3: a part-gated step outside the owner table, a part test inside a run body, or an
    owner-shaped `if:` hidden in a block scalar gives a part work its seed does not price. A fixed
    line counts only at its structural position with its exact indentation (pass 3 A2), and every
    owner step's distinctive work sits once in the job, inside that step (pass 3 A1).
    """
    lines = _job_lines(part_job)
    positions = _fixed_line_positions(part_job)
    fixed: dict[int, str] = {}
    problems: list[str] = []
    for where, template in OTHER_PART_REFERENCE_LINES:
        expected = template.replace("{count}", str(part_count))
        at = [i for i in positions[where] if lines[i] == expected]
        if len(at) != 1:
            problems.append(f"MISSING OR REPEATED at {where}: {expected.strip()}")
        fixed.update((i, expected) for i in at)
    owner_if_lines = set()
    for name, start, body in _steps(part_job):
        if name in ONCE_PER_RUN_OWNERS:
            for offset, line in enumerate(body):
                if line.startswith(STEP_IF_INDENT) or line.startswith("      - if: "):
                    owner_if_lines.add(start + offset)
                    break
    stray: list[str] = []
    for index, line in enumerate(lines):
        if not PART_REFERENCE.search(line) or index in owner_if_lines or index in fixed:
            continue
        stray.append(line.strip())
    return stray + problems + owned_work_problems(part_job)


def part_seeds(weights: dict, part_count: int) -> list[int]:
    """Each part's seed: the table's partSeedMillis, extended with its last seed up to part_count.

    CI-ORACLE-PART-SEEDS-HEAD-SKEW-1: on pull_request the workflow comes from the merge ref and the table
    from the PR head, so a head older than the 3 -> 5 split (5373a3de) has 3 seeds for 5 parts. The split
    gave parts 4 and 5 part 3's seed; a shorter table gets the same rule (the workflow prints
    `pipeline part seeds padded seeds=<n> parts=<m>`). No seed, more seeds than parts, or a seed that is
    not a whole non-negative number is refused, as the workflow refuses it.
    """
    seeds = weights.get("partSeedMillis")
    # Capped at MAX_MILLIS like every weight (adversary-348e3eed.json A1: one Int64-max seed, padded to
    # every part, overflowed the workflow's [long] part loads to Double and put every shard on part 1).
    if not isinstance(seeds, list) or not all(_is_whole(seed) and 0 <= seed <= MAX_MILLIS for seed in seeds):
        raise ValueError(f"partSeedMillis must be a list of whole milliseconds from 0 to {MAX_MILLIS}")
    if not 1 <= len(seeds) <= part_count:
        raise ValueError(f"partSeedMillis must have one entry per part, or fewer to extend with the last (seeds={len(seeds)} parts={part_count})")
    return list(seeds) + [seeds[-1]] * (part_count - len(seeds))


def assign_parts(shards: list[Shard], weights: dict, part_count: int) -> tuple[dict[str, int], list[int]]:
    """Longest-first greedy onto the least-loaded part, seeded with each part's other work."""
    load = part_seeds(weights, part_count)
    part_of: dict[str, int] = {}
    ordered = sorted(shards, key=lambda shard: (-shard_millis(shard, weights), shard.index))
    for shard in ordered:
        target = 0
        for candidate in range(1, part_count):
            if load[candidate] < load[target]:
                target = candidate
        part_of[shard.name] = target + 1
        load[target] += shard_millis(shard, weights)
    return part_of, load
