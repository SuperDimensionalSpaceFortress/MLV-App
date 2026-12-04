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
    """Order of `Sort-Object` on a gtest name: culture-aware and case-insensitive first.

    Names hold only letters, digits, `_` and `.`. Punctuation sorts before digits, digits before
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
    return sorted(names, key=_powershell_sort_key)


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
    # PowerShell `-match` is case-insensitive; so is this.
    solo = re.compile(solo_pattern, re.IGNORECASE)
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
# Every line of the part job, other than an owner step's `if:`, that may reference the part: the
# check name, the strategy block, the part number the pipeline step reads (its `if ($part -eq 2)`
# legs are pinned by the step-body test), the dispatch check, and the artifact name. Each exactly once.
OTHER_PART_REFERENCE_LINES: tuple[str, ...] = (
    "name: Windows Product Oracles part ${{ matrix.part }}/{count}",
    "strategy:",
    "matrix:",
    "$part = [int]'${{ matrix.part }}'",
    "if ([int]'${{ strategy.job-total }}' -ne $partCount -or $part -lt 1 -or $part -gt $partCount) "
    "{ throw \"the part matrix dispatched ${{ strategy.job-total }} jobs and this is part $part, "
    "but the shard plan is split over $partCount parts\" }",
    "name: windows-product-oracles-pipeline-crash-forensics-part-${{ matrix.part }}",
)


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
        steps.append((names[0] if names else f"<unnamed {number}>", start, body))
    return steps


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
    """Lines referencing the part that are neither an owner step's `if:` key nor one of the fixed lines.

    Adversary A3: a part-gated step outside the owner table, a part test inside a run body, or an
    owner-shaped `if:` hidden in a block scalar gives a part work its seed does not price.
    """
    allowed = [line.replace("{count}", str(part_count)) for line in OTHER_PART_REFERENCE_LINES]
    owner_if_lines = set()
    for name, start, body in _steps(part_job):
        if name in ONCE_PER_RUN_OWNERS:
            for offset, line in enumerate(body):
                if line.startswith(STEP_IF_INDENT) or line.startswith("      - if: "):
                    owner_if_lines.add(start + offset)
                    break
    stray: list[str] = []
    found: list[str] = []
    for index, line in enumerate(_job_lines(part_job)):
        if not PART_REFERENCE.search(line) or index in owner_if_lines:
            continue
        if line.strip() in allowed:
            found.append(line.strip())
        else:
            stray.append(line.strip())
    stray += [f"MISSING OR REPEATED: {line}" for line in allowed if found.count(line) != 1]
    return stray


def assign_parts(shards: list[Shard], weights: dict, part_count: int) -> tuple[dict[str, int], list[int]]:
    """Longest-first greedy onto the least-loaded part, seeded with each part's other work."""
    load = list(weights["partSeedMillis"])
    if len(load) != part_count:
        raise ValueError("partSeedMillis must have one entry per part")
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
