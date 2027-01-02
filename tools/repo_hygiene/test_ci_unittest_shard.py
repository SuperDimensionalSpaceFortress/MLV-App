from __future__ import annotations

import contextlib
import io
import json
import re
import sys
import tempfile
import time
import types
import unittest
from collections.abc import Callable
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import ci_unittest_shard as shard
from tools.repo_hygiene import ci_unittest_shard_timings as timings

REPO_ROOT = Path(__file__).resolve().parents[2]

_TESTS: list[unittest.TestCase] = []
_UNITS: dict[str, list[unittest.TestCase]] = {}
_COUNTS: dict[str, int] = {}


def setUpModule() -> None:  # noqa: N802
    # Collecting imports every test module, so it is done once, and only when this module
    # runs: at import time this module would be collected while still half-defined.
    global _TESTS, _UNITS, _COUNTS
    _TESTS = shard.collect_tests()
    _UNITS = shard.group_units(_TESTS)
    _COUNTS = {key: len(items) for key, items in _UNITS.items()}


class AssignTests(unittest.TestCase):
    def test_every_class_lands_in_exactly_one_shard(self) -> None:
        for profile in shard.PROFILES:
            weights = shard.load_weights(profile)
            for shards in (1, 2, 4, 7):
                with self.subTest(profile=profile, shards=shards):
                    buckets = shard.assign(_COUNTS, shards, weights)
                    self.assertEqual(len(buckets), shards)
                    self.assertEqual(
                        sorted(name for bucket in buckets for name in bucket), sorted(_COUNTS)
                    )

    def test_assignment_is_deterministic_and_independent_of_input_order(self) -> None:
        weights = shard.load_weights("windows")
        reversed_counts = dict(reversed(list(_COUNTS.items())))
        self.assertEqual(shard.assign(_COUNTS, 6, weights), shard.assign(reversed_counts, 6, weights))

    def test_a_class_the_table_does_not_know_is_still_assigned(self) -> None:
        counts = {**_COUNTS, "tools.repo_hygiene.test_brand_new_file.BrandNewTests": 3}
        buckets = shard.assign(counts, 4, shard.load_weights("ubuntu"))
        self.assertEqual(
            sum("tools.repo_hygiene.test_brand_new_file.BrandNewTests" in b for b in buckets), 1
        )

    def test_an_unmeasured_class_is_weighted_by_its_test_count(self) -> None:
        self.assertEqual(shard.unit_weight("x.Y", 10, {}), 10 * shard.DEFAULT_TEST_SECONDS)
        self.assertEqual(shard.unit_weight("x.Y", 10, {"x.Y": 3.0}), 3.0)

    def test_the_heaviest_classes_are_spread_across_shards(self) -> None:
        for profile in shard.PROFILES:
            weights = shard.load_weights(profile)
            heaviest = sorted(weights, key=weights.get, reverse=True)[:4]
            buckets = shard.assign(_COUNTS, 4, weights)
            homes = {index for name in heaviest for index, b in enumerate(buckets) if name in b}
            self.assertEqual(len(homes), 4, profile)

    def test_no_shard_is_far_above_the_mean_load(self) -> None:
        # The point of weighting: the longest shard stays near the mean, so wall time is
        # the mean plus setup rather than the unlucky bucket.
        for profile, shards in (("windows", 7), ("ubuntu", UBUNTU_LIGHT_SHARDS)):
            weights = shard.load_weights(profile)
            buckets = shard.assign(_COUNTS, shards, weights)
            loads = [
                sum(shard.unit_weight(key, _COUNTS[key], weights) for key in bucket)
                for bucket in buckets
            ]
            mean = sum(loads) / shards
            self.assertLess(max(loads), mean * 1.15, f"{profile}: {loads}")

    def test_zero_shards_is_refused(self) -> None:
        with self.assertRaises(ValueError):
            shard.assign({"tools.repo_hygiene.test_x.X": 1}, 0, {})

    def test_every_measured_class_still_exists(self) -> None:
        # A renamed or deleted class would leave a stale weight that skews the balance.
        for profile in shard.PROFILES:
            with self.subTest(profile=profile):
                self.assertEqual(set(shard.load_weights(profile)) - set(_COUNTS), set())

    def test_an_unknown_profile_is_refused(self) -> None:
        with self.assertRaises(ValueError):
            shard.load_weights("solaris")

    def test_a_malformed_weight_table_is_refused(self) -> None:
        # Adversary A1 sibling (r1, 980a921c): a boolean or non-finite weight is not seconds.
        bad = (
            {"schema": 1, "seconds": {"windows": {"a.A": True}}},
            {"schema": 1, "seconds": {"windows": {"a.A": "3"}}},
            {"schema": 1, "seconds": {"windows": {"a.A": None}}},
            {"schema": 1, "seconds": {"windows": {"a.A": -1.0}}},
            {"schema": 1, "seconds": {"windows": ["a.A"]}},
            {"schema": 1, "seconds": ["windows"]},
        )
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "weights.json"
            for table in bad:
                with self.subTest(table=table):
                    path.write_text(json.dumps(table), encoding="utf-8")
                    with self.assertRaises(ValueError):
                        shard.load_weights("windows", path)
            path.write_text('{"schema": 1, "seconds": {"windows": {"a.A": Infinity}}}', encoding="utf-8")
            with self.assertRaises(ValueError):
                shard.load_weights("windows", path)
            path.write_text(json.dumps({"schema": 1, "seconds": {"windows": {"a.A": 2, "b.B": 0.5}}}), encoding="utf-8")
            self.assertEqual(shard.load_weights("windows", path), {"a.A": 2.0, "b.B": 0.5})


class CoverageTests(unittest.TestCase):
    def test_shards_are_an_exact_cover_of_discover(self) -> None:
        expected = sorted(test.id() for test in _TESTS)
        for profile, shards in (("windows", 7), ("ubuntu", UBUNTU_LIGHT_SHARDS)):
            with self.subTest(profile=profile):
                buckets = shard.assign(_COUNTS, shards, shard.load_weights(profile))
                covered = sorted(
                    test.id() for bucket in buckets for test in shard.shard_tests(_UNITS, bucket)
                )
                self.assertEqual(covered, expected)

    def test_a_shard_keeps_each_class_and_module_contiguous(self) -> None:
        # setUpClass/setUpModule fixtures run once per run of adjacent tests, so a shard
        # must not interleave classes or modules.
        buckets = shard.assign(_COUNTS, 7, shard.load_weights("windows"))
        for bucket in buckets:
            keys = [shard.unit_key(test) for test in shard.shard_tests(_UNITS, bucket)]
            collapsed = [key for index, key in enumerate(keys) if index == 0 or key != keys[index - 1]]
            self.assertEqual(len(collapsed), len(set(collapsed)))
            modules = [key.rsplit(".", 1)[0] for key in collapsed]
            collapsed_modules = [m for index, m in enumerate(modules) if index == 0 or m != modules[index - 1]]
            self.assertEqual(len(collapsed_modules), len(set(collapsed_modules)))

    def test_no_collected_module_failed_to_import(self) -> None:
        self.assertEqual(shard.import_failures(_TESTS), [])

    def test_the_planned_jobs_are_an_exact_cover_of_discover(self) -> None:
        # CI-WINDOWS-UNITTEST-SHARD-8-1: windows runs the 7-way partition plus the heavy job's
        # parts; together they must hold every discovered id exactly once. Ubuntu has no heavy
        # set, so its 3-way partition alone must still cover everything.
        expected = sorted(test.id() for test in _TESTS)
        for profile, shards in (("windows", 7), ("ubuntu", UBUNTU_LIGHT_SHARDS)):
            with self.subTest(profile=profile):
                partition, heavy = shard.plan_buckets(_COUNTS, profile, shards)
                self.assertEqual(len(partition), shards)
                covered = sorted(
                    test.id() for bucket in [*partition, *heavy] for test in shard.shard_tests(_UNITS, bucket)
                )
                self.assertEqual(covered, expected)
                if profile == "ubuntu":
                    self.assertEqual(heavy, [])

    def test_the_partition_excludes_exactly_the_heavy_set(self) -> None:
        classes, parts = shard.load_heavy_set("windows")
        partition, heavy = shard.plan_buckets(_COUNTS, "windows", 7)
        self.assertEqual(len(heavy), parts)
        self.assertEqual(sorted(key for bucket in heavy for key in bucket), sorted(classes))
        self.assertEqual({key for bucket in partition for key in bucket} & set(classes), set())


WORKFLOW = REPO_ROOT / ".github" / "workflows" / "tests.yml"
WINDOWS_SHARD_JOB = "repo-hygiene-python-windows-shard"
# Seconds a shard job spends outside its tests (checkout with fetch-depth 0, setup-python,
# the pip installs, --verify-partition): 90-130 s measured on hosted Windows, run 38710168638.
SETUP_SECONDS = 150
# A shard is expected at no more than this share of its job's timeout-minutes, so a runner
# twice as slow as the table still finishes. Shard 2/8 was expected at 26 % of its 40 min
# cap by a stale table, took 31 min (78 %), and was cancelled three times on PR #442.
# 50 min cap since 2026-10-17; budget kept at the former 24 min (40 * 60 * 0.6 = 50 * 60 * 0.48).
CAP_SHARE = 0.48
# The absolute expected-time budget per shard. The cap was raised for runner variance, not to
# admit a heavier shard, so growth past this still fails whatever CAP_SHARE and the cap say.
MAX_BUDGET_SECONDS = 24 * 60
# Tests of classes the table has no row for are weighted by count, not measured.
MAX_UNMEASURED_TEST_SHARE = 0.05


UBUNTU_SHARD_JOB = "repo-hygiene-python-ubuntu-shard"
WINDOWS_HEAVY_JOB = "repo-hygiene-python-windows-unittest-heavy"
WINDOWS_AGGREGATE_JOB = "repo-hygiene-python-windows"
HEAVY_RUN = "python -m tools.repo_hygiene.ci_unittest_shard --profile windows --heavy-part ${{ matrix.part }}"
# ...and no windows unittest job may be expected above this share of that budget: at least 15 %
# headroom, so a PR that adds tests does not tip a shard over it. Master sat at 1439 of 1440 s
# (99.9 %) and merge_group run 40233119003 failed at 1445 s.
MAX_CAP_SHARE_USED = 0.85
# CI-WINDOWS-UNITTEST-SHARD-HEADROOM-3: the windows light shard count (the `--of` of the unittest
# steps; the matrix carries one more shard for the tail steps) and the heavy part count the workflow
# and ci_unittest_heavy_set.json run. Seven light shards sat every shard at 1074 s of weight (150 s
# of setup on top is the 1224 s limit), so any PR that added a test class went red; the headroom now
# comes from the heavy set (moving measured classes there and raising its parts), which edits no
# workflow `run:` step. A change of either count has to change these constants in the same commit as
# the workflow and the heavy set.
WINDOWS_LIGHT_SHARDS = 7
# CI-TESTS-WALL-TIME-1: 14 -> 23 with the windows rows re-derived from hosted logs (see ci_unittest_heavy_set.json).
WINDOWS_HEAVY_PARTS = 23
# CI-UBUNTU-UNITTEST-SHARD-HEADROOM-1: the ubuntu analogue. Three light shards held 1274 s of weight each
# (hosted jobs measured 14.5-30.3 min, median 18 / 20.6 / 22.1 min for shards 1-3, 20 runs), so shard 3/4
# hit its 30 min cap on #928 71ef6f07 (job 140856692786). The ubuntu suite weighs 3822 s, so six light
# shards (637 s each) are what keeps every shard at half its cap or less. The workflow's matrix is the
# six light shards plus one more shard for the tail steps (a job of its own, as before). A change of
# the count has to change this constant in the same commit as the workflow.
UBUNTU_LIGHT_SHARDS = 6
# Seconds an ubuntu shard job spends outside its tests (checkout with fetch-depth 0, setup-python, the pip
# installs, --verify-partition): 31-47 s measured over 12 jobs in four hosted runs; 60 s leaves margin.
UBUNTU_SETUP_SECONDS = 60
# The tail steps (release evidence, output budget, golden provenance, vendored payloads, verify-policy,
# pinned tokens, k9 witness): 9-12 s measured over four hosted runs, the whole of the tail shard's work.
UBUNTU_TAIL_SECONDS = 15
# The ubuntu budget: a shard is expected at no more than half its job's timeout-minutes (900 s of 30 min),
# so a runner twice as slow as the table still finishes inside the cap. The measured spread between hosted
# runs of one shard was up to 1.4x, which is why the headroom row below also applies MAX_CAP_SHARE_USED.
UBUNTU_CAP_SHARE = 0.5
UBUNTU_TAIL_COMMANDS = (
    "python -m unittest tools.release.test_release_evidence -v",
    "python -m unittest tools.gates.test_output_budget -v",
    "python -m tools.repo_hygiene.pipeline_golden_provenance --repo-root .",
    "python -m tools.repo_hygiene.vendored_native_payloads --repo-root .",
    "python tools/repo-hygiene/hygiene.py --repo-root . verify-policy",
    "python tools/docs/check_pinned_tokens.py",
    "python -m tools.repo_hygiene.k9_witness tree HEAD",
)


def _workflow_job(job_name: str) -> str:
    text = WORKFLOW.read_text(encoding="utf-8").replace("\r\n", "\n")
    start = re.search(rf"(?m)^  {re.escape(job_name)}:$", text)
    assert start is not None, job_name
    following = re.search(r"(?m)^  [a-z0-9-]+:$", text[start.end() :])
    return text[start.start() : start.end() + following.start() if following else len(text)]


def _windows_shard_job() -> str:
    return _workflow_job(WINDOWS_SHARD_JOB)


SHARD_TOOL = "python -m tools.repo_hygiene.ci_unittest_shard --profile windows"
# The light job's two tool steps, character for character. The pin below does not parse spellings
# (argparse takes `--of=8`, `--o 8`, quotes, a later override, a PowerShell continuation; YAML takes
# quoted keys), it requires these exact lines and refuses any other line that names the tool.
_LIGHT_RUN_VERIFY = f"        run: {SHARD_TOOL} --of {WINDOWS_LIGHT_SHARDS} --verify-partition"
_LIGHT_RUN_SHARD = f"        run: {SHARD_TOOL} --of {WINDOWS_LIGHT_SHARDS} --shard ${{{{ matrix.shard }}}}"


def _strategy_block(key: str, count: int) -> str:
    """A job's whole ``strategy`` block with one matrix axis and nothing else, up to its ``steps``."""
    listed = ", ".join(str(n) for n in range(1, count + 1))
    return f"    strategy:\n      fail-fast: false\n      matrix:\n        {key}: [{listed}]\n\n    steps:\n"


def _run_step_of(job: str) -> int:
    """The ``--of`` of the job's shard run step, read from its exact line."""
    found = re.search(
        r"(?m)^        run: python -m tools\.repo_hygiene\.ci_unittest_shard --profile windows "
        r"--of (\d+) --shard \$\{\{ matrix\.shard \}\}$",
        job,
    )
    assert found is not None, "the windows shard run step is not the pinned line"
    return int(found.group(1))


def _windows_count_problems(light_job: str, heavy_job: str, heavy_parts: int) -> list[str]:
    """Where the windows workflow and the heavy set disagree with the pinned counts (empty: they agree)."""
    problems: list[str] = []
    allowed = {_LIGHT_RUN_VERIFY.strip(), _LIGHT_RUN_SHARD.strip()}
    for line in (_LIGHT_RUN_VERIFY, _LIGHT_RUN_SHARD):
        if light_job.count(line + "\n") != 1:
            problems.append(f"the light job lacks exactly one line {line.strip()!r}")
    for line in light_job.splitlines():
        text = line.strip()
        if text.startswith("#") or text in allowed:
            continue
        if "ci_unittest_shard" in text or re.search(r"--`?o`?f?\b", text):
            problems.append(f"another light job line names the tool or an --of/--o option: {text}")
    if _strategy_block("shard", WINDOWS_LIGHT_SHARDS + 1) not in light_job:
        problems.append(f"the light strategy block is not just shard 1..{WINDOWS_LIGHT_SHARDS + 1}")
    if _strategy_block("part", WINDOWS_HEAVY_PARTS) not in heavy_job:
        problems.append(f"the heavy strategy block is not just part 1..{WINDOWS_HEAVY_PARTS}")
    if heavy_parts != WINDOWS_HEAVY_PARTS:
        problems.append(f"the heavy set runs {heavy_parts} parts, not {WINDOWS_HEAVY_PARTS}")
    return problems


class ShardDurationBudgetTests(unittest.TestCase):
    def test_windows_heavy_part_does_not_repeat_the_leg_plan_and_heat_overload(self) -> None:
        # Both landed on 10/23 at 669.3 s combined. In five successful merge groups
        # even their fastest pair took 1261.5 s before setup. Keep them apart.
        pair = {
            "tools.repo_hygiene.test_venue_lease_batch.VenueLeaseBatchLegPlanEarlyRoundTests",
            "tools.repo_hygiene.test_venue_thermal_gate_unpaced_cpu.UnpacedCpuStartHeatRunnerTests",
        }
        _, heavy = shard.plan_buckets(_COUNTS, "windows", WINDOWS_LIGHT_SHARDS)
        self.assertEqual(sum(bool(pair.intersection(part)) for part in heavy), 2)

    def test_every_windows_unittest_shard_is_expected_within_the_cap_share(self) -> None:
        job = _windows_shard_job()
        cap = re.search(r"(?m)^    timeout-minutes: (\d+)$", job)
        of = _run_step_of(job)
        self.assertIsNotNone(cap)
        budget = int(cap.group(1)) * 60 * CAP_SHARE
        weights = shard.load_weights("windows")
        buckets, _heavy = shard.plan_buckets(_COUNTS, "windows", of)
        expected = [
            SETUP_SECONDS + sum(shard.unit_weight(key, _COUNTS[key], weights) for key in bucket)
            for bucket in buckets
        ]
        for index, seconds in enumerate(expected, start=1):
            self.assertLessEqual(
                seconds,
                budget,
                f"windows shard {index}/{of} is expected at {seconds:.0f} s, over "
                f"{CAP_SHARE:.0%} of its {cap.group(1)} min cap ({budget:.0f} s); re-derive "
                "ci_unittest_shard_weights.json from fresh hosted logs or add shards",
            )

    def test_every_windows_unittest_shard_keeps_headroom_under_the_cap_share(self) -> None:
        job = _windows_shard_job()
        cap = re.search(r"(?m)^    timeout-minutes: (\d+)$", job)
        of = _run_step_of(job)
        self.assertIsNotNone(cap)
        budget = int(cap.group(1)) * 60 * CAP_SHARE
        limit = budget * MAX_CAP_SHARE_USED
        weights = shard.load_weights("windows")
        buckets, _heavy = shard.plan_buckets(_COUNTS, "windows", of)
        for index, bucket in enumerate(buckets, start=1):
            seconds = SETUP_SECONDS + sum(shard.unit_weight(key, _COUNTS[key], weights) for key in bucket)
            self.assertLessEqual(
                seconds,
                limit,
                f"windows shard {index}/{of} is expected at {seconds:.1f} s, "
                f"{seconds / budget:.1%} of its cap share ({budget:.0f} s); the limit is "
                f"{MAX_CAP_SHARE_USED:.0%} ({limit:.0f} s) so new tests have headroom; move a measured "
                "class into ci_unittest_heavy_set.json or re-derive the weights from hosted logs",
            )

    def test_every_heavy_part_is_expected_within_its_cap_share_with_headroom(self) -> None:
        job = _workflow_job(WINDOWS_HEAVY_JOB)
        cap = re.search(r"(?m)^    timeout-minutes: (\d+)$", job)
        self.assertIsNotNone(cap)
        budget = int(cap.group(1)) * 60 * CAP_SHARE
        self.assertLessEqual(budget, MAX_BUDGET_SECONDS + 1e-6)
        limit = budget * MAX_CAP_SHARE_USED
        weights = shard.load_weights("windows")
        _partition, heavy = shard.plan_buckets(_COUNTS, "windows", 7)
        self.assertTrue(heavy)
        for index, bucket in enumerate(heavy, start=1):
            seconds = SETUP_SECONDS + sum(shard.unit_weight(key, _COUNTS[key], weights) for key in bucket)
            self.assertLessEqual(
                seconds,
                limit,
                f"windows heavy part {index}/{len(heavy)} is expected at {seconds:.1f} s, over "
                f"{MAX_CAP_SHARE_USED:.0%} of its {cap.group(1)} min cap share ({limit:.0f} s); "
                "raise the heavy set's parts",
            )

    def test_the_workflow_and_heavy_set_carry_the_pinned_shard_and_part_counts(self) -> None:
        # A future count change is caught here: the workflow's `--of` (partition proof and run step),
        # its light shard matrix (the light shards plus the one tail shard), its heavy matrix and the
        # heavy set's parts must all agree with the constants above, so one cannot move without the others.
        problems = _windows_count_problems(
            _windows_shard_job(), _workflow_job(WINDOWS_HEAVY_JOB), shard.load_heavy_set("windows")[1]
        )
        self.assertEqual(problems, [])

    def test_the_count_pin_fails_on_every_way_to_run_other_than_the_pinned_counts(self) -> None:
        # CI-WINDOWS-UNITTEST-SHARD-HEADROOM-3 r2 (adversary A1, A2): the pin requires the exact run lines
        # and the exact strategy blocks, so each of these edits of the real jobs must leave a problem behind.
        light = _windows_shard_job()
        heavy = _workflow_job(WINDOWS_HEAVY_JOB)
        parts = shard.load_heavy_set("windows")[1]
        self.assertEqual(_windows_count_problems(light, heavy, parts), [])
        run = "--of 7 --shard ${{ matrix.shard }}"
        self.assertIn(run, light)
        light_mutations = {
            "later --of override, quoted": run + ' --of "8"',
            "later --of override, bare": run + " --of 8",
            "later --of=N override": run + " --of=8",
            "later signed --of override": run + " --of=+8",
            "later --of with a tab": run + " --of\t8",
            "later abbreviated --o override": run + " --o 8",
            "PowerShell continuation line with --of": run + " `\n          --of 8",
            "PowerShell escaped option name": run + " --`of 8",
            "block scalar with a continuation": run + " `\n          --of=8",
            "the count itself changed": "--of 8 --shard ${{ matrix.shard }}",
            "double blank before the count": "--of  8 --shard ${{ matrix.shard }}",
            "the count from an expression": "--of ${{ matrix.of }} --shard ${{ matrix.shard }}",
        }
        for label, replacement in light_mutations.items():
            with self.subTest(light=label):
                self.assertNotEqual(
                    _windows_count_problems(light.replace(run, replacement), heavy, parts), []
                )
        matrix = "        shard: [1, 2, 3, 4, 5, 6, 7, 8]"
        heavy_matrix = re.search(r"(?m)^        part: \[[0-9, ]+\]$", heavy)
        self.assertIn(matrix, light)
        self.assertIsNotNone(heavy_matrix)
        matrix_mutations = {
            "light exclude": (light.replace(matrix, matrix + "\n        exclude:\n          - shard: 7"), heavy),
            "light include": (light.replace(matrix, matrix + "\n        include:\n          - shard: 9"), heavy),
            "light shard dropped": (light.replace(matrix, "        shard: [1, 2, 3, 4, 5, 6, 7]"), heavy),
            "light quoted exclude": (light.replace(matrix, matrix + '\n        "exclude": [{shard: 7}]'), heavy),
            "light extra axis": (light.replace(matrix, matrix + '\n        "replica": [1, 2]'), heavy),
            "heavy quoted exclude": (
                light,
                heavy.replace(heavy_matrix.group(0), heavy_matrix.group(0) + f'\n        "exclude": [{{part: {parts}}}]'),
            ),
            "heavy quoted include": (
                light,
                heavy.replace(heavy_matrix.group(0), heavy_matrix.group(0) + '\n        "include": [{part: 99}]'),
            ),
            "heavy extra axis": (
                light,
                heavy.replace(heavy_matrix.group(0), heavy_matrix.group(0) + '\n        "replica": [1, 2]'),
            ),
            "heavy exclude": (
                light,
                heavy.replace(heavy_matrix.group(0), heavy_matrix.group(0) + f"\n        exclude:\n          - part: {parts}"),
            ),
            "heavy include": (
                light,
                heavy.replace(heavy_matrix.group(0), heavy_matrix.group(0) + "\n        include:\n          - part: 99"),
            ),
            "heavy part dropped": (light, heavy.replace(heavy_matrix.group(0), "        part: [1, 2, 3]")),
        }
        for label, (changed_light, changed_heavy) in matrix_mutations.items():
            with self.subTest(matrix=label):
                self.assertNotEqual(_windows_count_problems(changed_light, changed_heavy, parts), [])
        self.assertNotEqual(_windows_count_problems(light, heavy, parts + 1), [])

    def test_the_expected_time_budget_stays_at_the_original_24_minutes(self) -> None:
        # Raising the job cap 40 -> 50 must not buy a looser per-shard budget: the share
        # constant is tightened so cap * share still comes to the former 24 min.
        cap = re.search(r"(?m)^    timeout-minutes: (\d+)$", _windows_shard_job())
        self.assertIsNotNone(cap)
        self.assertLessEqual(int(cap.group(1)) * 60 * CAP_SHARE, MAX_BUDGET_SECONDS + 1e-6)

    def test_the_table_measures_nearly_every_discovered_test(self) -> None:
        # An unmeasured class costs DEFAULT_TEST_SECONDS per test whatever it really takes;
        # 101 of them hid that shard 2 was at 31 min while the table claimed 10.6. Every
        # profile is pinned (CoS on #449: ubuntu was left out, 22.3 % unmeasured then).
        for profile in shard.PROFILES:
            with self.subTest(profile=profile):
                weights = shard.load_weights(profile)
                unmeasured = {key: n for key, n in _COUNTS.items() if key not in weights}
                share = sum(unmeasured.values()) / sum(_COUNTS.values())
                self.assertLessEqual(
                    share,
                    MAX_UNMEASURED_TEST_SHARE,
                    f"{profile}: {sum(unmeasured.values())} tests in {len(unmeasured)} classes have no "
                    f"measured weight ({share:.0%}); re-run ci_unittest_shard_timings on hosted logs",
                )


# A discovered class may go without a weight row only with a reason written here. Empty today: a
# class with no row is silently weighted DEFAULT_TEST_SECONDS per test, which is how five
# test_venue_thermal_gate classes sat unweighted while the windows shard they landed on drifted
# to ~1259 s against its 1224 s limit (CI-SHARD-WEIGHTS-THERMAL-PARITY-CLASSES-1).
UNWEIGHTED_EXEMPT: dict[str, str] = {}


class EveryClassHasWeightRowTests(unittest.TestCase):
    def test_every_discovered_class_has_a_weight_row_in_every_profile(self) -> None:
        for profile in shard.PROFILES:
            with self.subTest(profile=profile):
                weights = shard.load_weights(profile)
                unweighted = sorted(key for key in _COUNTS if key not in weights and key not in UNWEIGHTED_EXEMPT)
                self.assertFalse(
                    unweighted,
                    f"{profile}: {len(unweighted)} discovered classes have no row in "
                    "ci_unittest_shard_weights.json, so each is weighted at DEFAULT_TEST_SECONDS per "
                    "test and the shard headroom guards pass only because the class is unweighted; "
                    "measure each (ci_unittest_shard_timings.class_seconds over a stamped "
                    "`unittest -v` run) and add its row: " + ", ".join(unweighted),
                )

    def test_every_exemption_is_a_discovered_unweighted_class_with_a_reason(self) -> None:
        for key, reason in UNWEIGHTED_EXEMPT.items():
            with self.subTest(key=key):
                self.assertIn(key, _COUNTS, "a stale exemption: discover no longer collects this class")
                self.assertTrue(reason.strip(), "an exemption names its reason")
                for profile in shard.PROFILES:
                    self.assertNotIn(key, shard.load_weights(profile), f"{profile} now weights it: drop the exemption")


_UBUNTU_TOOL = "python -m tools.repo_hygiene.ci_unittest_shard --profile ubuntu"
_UBUNTU_RUN_VERIFY = f"        run: {_UBUNTU_TOOL} --of {UBUNTU_LIGHT_SHARDS} --verify-partition"
_UBUNTU_RUN_SHARD = f"        run: {_UBUNTU_TOOL} --of {UBUNTU_LIGHT_SHARDS} --shard ${{{{ matrix.shard }}}}"


def _ubuntu_run_step_of(job: str) -> int:
    """The ``--of`` of the ubuntu job's shard run step, read from its exact line."""
    found = re.search(
        r"(?m)^        run: python -m tools\.repo_hygiene\.ci_unittest_shard --profile ubuntu "
        r"--of (\d+) --shard \$\{\{ matrix\.shard \}\}$",
        job,
    )
    assert found is not None, "the ubuntu shard run step is not the pinned line"
    return int(found.group(1))


def _ubuntu_tail_shard(job: str) -> int:
    """The matrix shard that runs the tail steps, read from the tail step's exact ``if`` line."""
    found = re.search(r"(?m)^      - name: Run repo hygiene tail steps\n        if: matrix\.shard == (\d+)$", job)
    assert found is not None, "the ubuntu tail step is not the pinned step"
    return int(found.group(1))


def _ubuntu_expected_seconds(job: str) -> list[float]:
    """The predicted job seconds of every ubuntu shard: setup plus the bucket's weights for each light
    shard, then setup plus the tail steps for the tail shard."""
    of = _ubuntu_run_step_of(job)
    weights = shard.load_weights("ubuntu")
    buckets, _heavy = shard.plan_buckets(_COUNTS, "ubuntu", of)
    light = [
        UBUNTU_SETUP_SECONDS + sum(shard.unit_weight(key, _COUNTS[key], weights) for key in bucket)
        for bucket in buckets
    ]
    return [*light, UBUNTU_SETUP_SECONDS + UBUNTU_TAIL_SECONDS]


class UbuntuShardBudgetTests(unittest.TestCase):
    """CI-UBUNTU-UNITTEST-SHARD-HEADROOM-1: every ubuntu shard job is expected at half its cap or less."""

    def test_every_ubuntu_shard_is_expected_within_half_the_cap(self) -> None:
        job = _workflow_job(UBUNTU_SHARD_JOB)
        cap = re.search(r"(?m)^    timeout-minutes: (\d+)$", job)
        self.assertIsNotNone(cap)
        budget = int(cap.group(1)) * 60 * UBUNTU_CAP_SHARE
        expected = _ubuntu_expected_seconds(job)
        self.assertEqual(len(expected), _ubuntu_run_step_of(job) + 1)
        for index, seconds in enumerate(expected, start=1):
            self.assertLessEqual(
                seconds,
                budget,
                f"ubuntu shard {index}/{len(expected)} is expected at {seconds:.0f} s, over "
                f"{UBUNTU_CAP_SHARE:.0%} of its {cap.group(1)} min cap ({budget:.0f} s); "
                "re-derive ci_unittest_shard_weights.json from fresh hosted logs or add shards",
            )

    def test_every_ubuntu_shard_keeps_headroom_under_the_cap_share(self) -> None:
        job = _workflow_job(UBUNTU_SHARD_JOB)
        cap = re.search(r"(?m)^    timeout-minutes: (\d+)$", job)
        self.assertIsNotNone(cap)
        budget = int(cap.group(1)) * 60 * UBUNTU_CAP_SHARE
        limit = budget * MAX_CAP_SHARE_USED
        for index, seconds in enumerate(_ubuntu_expected_seconds(job), start=1):
            self.assertLessEqual(
                seconds,
                limit,
                f"ubuntu shard {index} is expected at {seconds:.1f} s, {seconds / budget:.1%} of its cap share "
                f"({budget:.0f} s); the limit is {MAX_CAP_SHARE_USED:.0%} ({limit:.0f} s) so new tests have "
                "headroom; add an ubuntu shard or re-derive the weights from hosted logs",
            )

    def test_the_ubuntu_workflow_carries_the_pinned_shard_count_and_the_tail_steps_once(self) -> None:
        # The job's two tool lines, its strategy block (the light shards plus one tail shard), the unittest
        # step's `if` and the tail step's `if` are pinned character for character, so the matrix, `--of` and
        # the tail shard cannot move one without the others; every tail command still runs, once, in the
        # tail shard.
        job = _workflow_job(UBUNTU_SHARD_JOB)
        problems: list[str] = []
        allowed = {_UBUNTU_RUN_VERIFY.strip(), _UBUNTU_RUN_SHARD.strip()}
        for line in (_UBUNTU_RUN_VERIFY, _UBUNTU_RUN_SHARD):
            if job.count(line + "\n") != 1:
                problems.append(f"the ubuntu job lacks exactly one line {line.strip()!r}")
        for line in job.splitlines():
            text = line.strip()
            if text.startswith("#") or text in allowed:
                continue
            if "ci_unittest_shard" in text or re.search(r"--`?o`?f?\b", text):
                problems.append(f"another ubuntu job line names the tool or an --of/--o option: {text}")
        tail_shard = UBUNTU_LIGHT_SHARDS + 1
        if _strategy_block("shard", tail_shard) not in job:
            problems.append(f"the ubuntu strategy block is not just shard 1..{tail_shard}")
        step = (
            f"      - name: Run repo hygiene unittest shard ${{{{ matrix.shard }}}}/{UBUNTU_LIGHT_SHARDS}\n"
            f"        if: matrix.shard <= {UBUNTU_LIGHT_SHARDS}\n"
        )
        if step not in job:
            problems.append("the ubuntu unittest step is not the pinned name and `if` for the light shard count")
        if f"    name: Repo Hygiene Python ubuntu shard ${{{{ matrix.shard }}}}/{tail_shard}\n" not in job:
            problems.append("the ubuntu job name does not carry the pinned matrix size")
        if _ubuntu_tail_shard(job) != tail_shard:
            problems.append(f"the tail steps do not run in shard {tail_shard}")
        for command in UBUNTU_TAIL_COMMANDS:
            if job.count(f"          {command}\n") != 1:
                problems.append(f"the tail command is not present exactly once: {command}")
        self.assertEqual(problems, [])

    def test_the_budget_row_fails_for_a_heavier_ubuntu_shard(self) -> None:
        # A partition the budget must refuse: the former three light shards, 1274 s of weight each.
        job = _workflow_job(UBUNTU_SHARD_JOB)
        three_way = job.replace(f"--of {UBUNTU_LIGHT_SHARDS} --shard", "--of 3 --shard")
        self.assertNotEqual(three_way, job)
        budget = int(re.search(r"(?m)^    timeout-minutes: (\d+)$", job).group(1)) * 60 * UBUNTU_CAP_SHARE
        self.assertGreater(max(_ubuntu_expected_seconds(three_way)), budget)


class JobCapPinTests(unittest.TestCase):
    def test_the_runner_job_caps_equal_the_workflow_timeout_minutes(self) -> None:
        # The 75 % warning is only a warning about the real cancel point if the runner's cap
        # constant is the job's `timeout-minutes`; a cap change on one side goes red here.
        for profile, job_name in (("ubuntu", UBUNTU_SHARD_JOB), ("windows", WINDOWS_SHARD_JOB)):
            with self.subTest(profile=profile):
                job = _workflow_job(job_name)
                cap = re.search(r"(?m)^    timeout-minutes: (\d+)$", job)
                self.assertIsNotNone(cap, job_name)
                self.assertIn(f"ci_unittest_shard --profile {profile} --of", job)
                self.assertEqual(shard.JOB_CAP_MINUTES[profile], int(cap.group(1)))

    def test_the_heavy_job_cap_equals_the_windows_runner_cap(self) -> None:
        # run_shard warns against JOB_CAP_MINUTES["windows"] in the heavy job too.
        cap = re.search(r"(?m)^    timeout-minutes: (\d+)$", _workflow_job(WINDOWS_HEAVY_JOB))
        self.assertIsNotNone(cap)
        self.assertEqual(shard.JOB_CAP_MINUTES["windows"], int(cap.group(1)))

    def test_every_profile_has_a_cap(self) -> None:
        self.assertEqual(set(shard.JOB_CAP_MINUTES), set(shard.PROFILES))

    def test_the_warn_threshold_is_three_quarters_of_the_cap(self) -> None:
        self.assertEqual(shard.BUDGET_WARN_SHARE, 0.75)
        self.assertEqual(shard.TOP_CLASSES, 10)


class JobStartEpochStepPinTests(unittest.TestCase):
    """CI-SHARD-JOB-START-EPOCH-WORKFLOW-STEP-1: the runner reads ``CI_SHARD_JOB_START_EPOCH``, so
    each unittest shard job's FIRST step must export it, before checkout, or the budget clock
    silently starts at main() again and the 75 % warning fires late."""

    # job name -> the command that reads the clock on that runner's default (ubuntu) or declared (windows) shell
    CLOCKS = {
        UBUNTU_SHARD_JOB: "date +%s",
        WINDOWS_SHARD_JOB: "[DateTimeOffset]::UtcNow.ToUnixTimeSeconds()",
        WINDOWS_HEAVY_JOB: "[DateTimeOffset]::UtcNow.ToUnixTimeSeconds()",
    }

    def _first_step(self, job_name: str) -> str:
        job = _workflow_job(job_name)
        steps = re.search(r"(?m)^    steps:\n", job)
        self.assertIsNotNone(steps, job_name)
        body = job[steps.end() :]
        following = re.search(r"(?m)^      - ", body[len("      - ") :])
        return body[: following.start() + len("      - ") if following else len(body)]

    def test_each_unittest_shard_job_starts_by_exporting_the_job_start_epoch(self) -> None:
        for job_name, clock in self.CLOCKS.items():
            with self.subTest(job=job_name):
                first = self._first_step(job_name)
                self.assertTrue(first.startswith("      - name: "), first)
                self.assertNotIn("uses:", first, "the epoch step must run before checkout")
                self.assertIn(shard.JOB_START_ENV, first)
                self.assertIn("GITHUB_ENV", first)
                self.assertIn(clock, first)
                self.assertNotIn("continue-on-error", first)

    def test_the_epoch_step_precedes_checkout(self) -> None:
        for job_name in self.CLOCKS:
            with self.subTest(job=job_name):
                job = _workflow_job(job_name)
                self.assertIn(shard.JOB_START_ENV, job)
                self.assertLess(job.index(shard.JOB_START_ENV), job.index("actions/checkout@"))


class HeavySetTests(unittest.TestCase):
    """CI-WINDOWS-UNITTEST-SHARD-8-1: the heaviest windows classes run in their own job.

    The 7-way partition excludes the tracked set in ci_unittest_heavy_set.json and the heavy
    job runs it, split into the set's ``parts``. Both read the one ``HEAVY_SET_PATH``, so the
    exclusion and the job that runs what was excluded cannot name different sets.
    """

    def _strip_comments(self, text: str) -> str:
        return re.sub(r"(?m)^\s*#.*$", "", text)

    def test_every_heavy_class_is_discovered_and_measured(self) -> None:
        # An unmeasured class would be sized by test count, and a stale one would vanish from
        # both the partition and the heavy job; --verify-partition also refuses the latter.
        classes, parts = shard.load_heavy_set("windows")
        self.assertTrue(classes)
        self.assertGreaterEqual(parts, 1)
        weights = shard.load_weights("windows")
        for key in classes:
            with self.subTest(key=key):
                self.assertIn(key, _COUNTS)
                self.assertIn(key, weights)

    def test_the_ubuntu_profile_has_no_heavy_set(self) -> None:
        self.assertEqual(shard.load_heavy_set("ubuntu"), ([], 0))

    def test_a_malformed_heavy_set_is_refused(self) -> None:
        bad = (
            {"schema": 1, "profiles": {"windows": {"parts": 0, "classes": ["a.A"]}}},
            {"schema": 1, "profiles": {"windows": {"parts": 2, "classes": ["a.A", "a.A"]}}},
            {"schema": 1, "profiles": {"windows": {"parts": 2, "classes": []}}},
            {"schema": 2, "profiles": {}},
            {"schema": 1, "profiles": {"solaris": {"parts": 1, "classes": ["a.A"]}}},
            # Adversary A1 (r1, 980a921c): a wrong shape must not be coerced into a valid one.
            {"schema": 1, "profiles": {"windows": {"parts": 1, "classes": {"a.A": False}}}},
            {"schema": 1, "profiles": {"windows": {"parts": 1, "classes": "a.A"}}},
            {"schema": 1, "profiles": {"windows": {"parts": 1, "classes": [None]}}},
            {"schema": 1, "profiles": {"windows": {"parts": 1, "classes": [""]}}},
            {"schema": True, "profiles": {"windows": {"parts": 1, "classes": ["a.A"]}}},
            {"schema": 1, "profiles": ["windows"]},
            {"schema": 1, "profiles": {"windows": ["a.A"]}},
            {"schema": 1, "profiles": {"windows": {"parts": True, "classes": ["a.A"]}}},
            [],
        )
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "heavy.json"
            for table in bad:
                with self.subTest(table=table):
                    path.write_text(json.dumps(table), encoding="utf-8")
                    with self.assertRaises(ValueError):
                        shard.load_heavy_set("windows", path)

    def test_a_heavy_class_that_discover_does_not_collect_fails_the_partition_proof(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "heavy.json"
            path.write_text(
                json.dumps({"schema": 1, "profiles": {"windows": {"parts": 1, "classes": ["tools.repo_hygiene.test_gone.Gone"]}}}),
                encoding="utf-8",
            )
            err = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                code = shard.verify_partition("windows", 7, heavy_path=path)
        self.assertEqual(code, 1)
        self.assertIn("tools.repo_hygiene.test_gone.Gone", err.getvalue())

    def test_the_partition_proof_covers_the_heavy_parts(self) -> None:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            code = shard.verify_partition("windows", 7)
        self.assertEqual(code, 0, out.getvalue())
        _classes, parts = shard.load_heavy_set("windows")
        for part in range(1, parts + 1):
            self.assertIn(f"heavy part {part}/{parts}:", out.getvalue())
        self.assertIn(f"shards and heavy parts total {len(_TESTS)}", out.getvalue())

    def test_the_heavy_part_cli_lists_its_part_and_refuses_a_bad_part(self) -> None:
        classes, parts = shard.load_heavy_set("windows")
        listed: list[str] = []
        for part in range(1, parts + 1):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = shard.main(["--repo-root", str(REPO_ROOT), "--profile", "windows", "--heavy-part", str(part), "--list"])
            self.assertEqual(code, 0)
            listed.extend(out.getvalue().split())
        self.assertEqual(sorted(listed), sorted(classes))
        for argv in (
            ["--profile", "windows", "--heavy-part", str(parts + 1)],
            ["--profile", "windows", "--heavy-part", "0"],
            ["--profile", "ubuntu", "--heavy-part", "1"],
            ["--profile", "windows", "--heavy-part", "1", "--shard", "1", "--of", "7"],
            ["--profile", "windows", "--heavy-part", "1", "--verify-partition", "--of", "7"],
            ["--profile", "windows", "--shard", "1"],
        ):
            with self.subTest(argv=argv), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                shard.main(["--repo-root", str(REPO_ROOT), *argv])

    def test_the_heavy_job_runs_each_part_of_the_tracked_set_once(self) -> None:
        _classes, parts = shard.load_heavy_set("windows")
        job = _workflow_job(WINDOWS_HEAVY_JOB)
        plain = self._strip_comments(job)
        matrix = re.search(r"(?m)^        part: \[([0-9, ]+)\]$", job)
        self.assertIsNotNone(matrix)
        self.assertEqual([int(n) for n in matrix.group(1).split(",")], list(range(1, parts + 1)))
        self.assertIn(f"    name: Repo Hygiene Python windows unittest heavy ${{{{ matrix.part }}}}/{parts}\n", job)
        self.assertIn("      fail-fast: false\n", job)
        # One step runs the tool, on the matrix's own part, unconditionally.
        self.assertEqual(plain.count("ci_unittest_shard"), 1)
        self.assertIn(f"        run: {HEAVY_RUN}\n", job)
        # Its only condition is the dispatch-order gate (CI-TESTS-WALL-TIME-1). The two conditional steps are the two
        # halves of the Python setup, one per kind of runner (CI-MQ-SELF-HOSTED-PYTHON-SETUP-1).
        self.assertEqual(re.findall(r"(?m)^\s+if:.*$", plain),
                         ["    if: ${{ !cancelled() && needs.windows-dispatch-order.result == 'success' }}",
                          "        if: runner.environment == 'github-hosted'",
                          "        if: runner.environment == 'self-hosted'"])
        self.assertNotRegex(plain, r"--heavy-part\s+(?!\$\{\{ matrix\.part \}\})")
        # Hosted in every event since CI-MQ-SELF-HOSTED-PYTHON-SETUP-1 r6.
        self.assertEqual(re.findall(r"(?m)^    [\"']?runs-on\b.*$", plain), ["    runs-on: windows-latest"])

    def test_the_shard_job_never_runs_a_heavy_part(self) -> None:
        self.assertNotIn("--heavy-part", _windows_shard_job())

    def test_the_heavy_job_has_the_shard_jobs_setup(self) -> None:
        def setup_steps(job: str, first_own_step: str) -> str:
            span = job[job.index("      - uses: actions/checkout@") : job.index(first_own_step)]
            # Comment lines directly above the job's own first step explain that step, not the setup
            # (the heavy step's "/6" label is stale on purpose, see the comment above it in tests.yml).
            return re.sub(r"(?:      #[^\n]*\n)+\Z", "", span)

        self.assertEqual(
            setup_steps(_workflow_job(WINDOWS_HEAVY_JOB), "      - name: Run repo hygiene heavy unittest part"),
            setup_steps(_windows_shard_job(), "      - name: Prove the unittest shards cover every discovered test"),
        )

    def test_the_required_windows_check_needs_the_heavy_job(self) -> None:
        aggregate = _workflow_job(WINDOWS_AGGREGATE_JOB)
        needs = re.search(r"(?m)^    needs: \[([a-z0-9, -]+)\]$", aggregate)
        self.assertIsNotNone(needs)
        self.assertIn(WINDOWS_HEAVY_JOB, [name.strip() for name in needs.group(1).split(",")])
        self.assertIn("    if: ${{ always() }}\n", aggregate)
        step = aggregate[aggregate.index("      - name: Require the heavy unittest job to have passed") :]
        step = step.split("\n      - ")[0]
        self.assertIn(f"UNITTEST_HEAVY_RESULT: ${{{{ needs.{WINDOWS_HEAVY_JOB}.result }}}}", step)
        self.assertIn('test "$UNITTEST_HEAVY_RESULT" = "success"', step)


class FakeClock:
    def __init__(self) -> None:
        self.now = 0.0

    def __call__(self) -> float:
        return self.now

    def advance(self, seconds: float) -> None:
        self.now += seconds


def _wait_until(predicate: Callable[[], bool], seconds: float = 10.0) -> None:
    deadline = time.monotonic() + seconds
    while not predicate() and time.monotonic() < deadline:
        time.sleep(0.01)


def _fake_case(
    clock: FakeClock, name: str, seconds: float, *, fail: bool = False, setup: float = 0.0, teardown: float = 0.0
) -> unittest.TestCase:
    """One test of a class built here (not at module level, so discovery never collects it).

    ``setup`` and ``teardown`` are the fake seconds its setUpClass and tearDownClass take.
    """

    def test_it(self: unittest.TestCase) -> None:
        clock.advance(seconds)
        if fail:
            self.fail("boom")

    members: dict[str, object] = {"test_it": test_it, "__module__": "fake_mod"}
    if setup:
        members["setUpClass"] = classmethod(lambda cls: clock.advance(setup))
    if teardown:
        members["tearDownClass"] = classmethod(lambda cls: clock.advance(teardown))
    cls = type(name, (unittest.TestCase,), members)
    return cls("test_it")


def _run_fake_shard(
    cases: list[tuple[str, float]],
    *,
    profile: str = "ubuntu",
    fail: bool = False,
    environ: dict | None = None,
    fixtures: dict[str, dict[str, float]] | None = None,
    run_kwargs: dict | None = None,
) -> tuple[int, str]:
    clock = FakeClock()
    tests = [_fake_case(clock, name, seconds, fail=fail, **(fixtures or {}).get(name, {})) for name, seconds in cases]
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = shard.run_shard(
            tests, profile, 2, 8, clock=clock, environ=environ or {}, stream=io.StringIO(), **(run_kwargs or {})
        )
    return code, out.getvalue()


class ShardTimingReportTests(unittest.TestCase):
    def _cases_at(self, share: float) -> list[tuple[str, float]]:
        total = shard.JOB_CAP_MINUTES["ubuntu"] * 60 * share
        return [("Quick", 100.0), ("Slow", total - 100.0)]

    def test_74_percent_of_the_cap_prints_no_warning(self) -> None:
        code, out = _run_fake_shard(self._cases_at(0.74))
        self.assertEqual(code, 0)
        self.assertNotIn("SHARD_BUDGET_WARN", out)
        self.assertNotIn("::warning", out)

    def test_exactly_75_percent_prints_no_warning(self) -> None:
        _, out = _run_fake_shard(self._cases_at(0.75))
        self.assertNotIn("SHARD_BUDGET_WARN", out)

    def test_76_percent_warns_and_names_the_slowest_class(self) -> None:
        code, out = _run_fake_shard(self._cases_at(0.76))
        self.assertEqual(code, 0, "a budget warning never changes the exit code")
        self.assertIn("SHARD_BUDGET_WARN", out)
        annotation = [line for line in out.splitlines() if line.startswith("::warning")]
        self.assertEqual(len(annotation), 1, out)
        self.assertTrue(annotation[0].startswith("::warning title=Shard budget::shard 2/8 used 76% of the 30 min job cap;"))
        self.assertIn("slowest class fake_mod.Slow ", annotation[0])
        self.assertNotIn("fake_mod.Quick", annotation[0])

    def test_the_cap_can_be_overridden_by_env_for_a_short_test(self) -> None:
        _, quiet = _run_fake_shard([("Slow", 70.0)])
        self.assertNotIn("SHARD_BUDGET_WARN", quiet)
        _, loud = _run_fake_shard([("Slow", 70.0)], environ={shard.CAP_ENV: "1"})
        self.assertIn("used 117% of the 1 min job cap", loud)

    def test_a_non_finite_or_unusable_cap_override_falls_back_to_the_default(self) -> None:
        # r3 hardening F3: "inf" and "1e1000" parse to infinity, which would mute the warning forever.
        default = float(shard.JOB_CAP_MINUTES["ubuntu"])
        for raw in ("inf", "-inf", "Infinity", "1e1000", "nan", "", "abc", "0", "-5"):
            with self.subTest(raw=raw):
                self.assertEqual(shard.job_cap_minutes("ubuntu", {shard.CAP_ENV: raw}), default)
        self.assertEqual(shard.job_cap_minutes("ubuntu", {shard.CAP_ENV: "1.5"}), 1.5)
        self.assertEqual(shard.job_cap_minutes("ubuntu", {}), default)

    def test_the_windows_profile_uses_the_windows_cap(self) -> None:
        cases = [("Slow", shard.JOB_CAP_MINUTES["windows"] * 60 * 0.8)]
        _, out = _run_fake_shard(cases, profile="windows")
        self.assertIn("of the 50 min job cap", out)

    def test_the_slowest_block_has_a_header_then_classes_descending(self) -> None:
        _, out = _run_fake_shard([("Fast", 5.0), ("Slow", 20.0), ("Mid", 10.0)])
        lines = out.splitlines()
        start = lines.index(next(line for line in lines if line.startswith("SHARD_SLOWEST")))
        self.assertEqual(lines[start], "SHARD_SLOWEST profile=ubuntu shard=2/8 total=35.0s")
        self.assertEqual(
            lines[start + 1 : start + 4],
            ["  20.0s fake_mod.Slow", "  10.0s fake_mod.Mid", "  5.0s fake_mod.Fast"],
        )

    def test_only_the_top_ten_classes_are_listed(self) -> None:
        seconds = {f"fake_mod.C{n:02d}": float(n) for n in range(1, 13)}
        block = shard.slowest_block("windows", 3, 7, 78.0, seconds)
        self.assertEqual(block[0], "SHARD_SLOWEST profile=windows shard=3/7 total=78.0s")
        self.assertEqual(len(block), 1 + 10)
        self.assertEqual(block[1], "  12.0s fake_mod.C12")
        self.assertEqual(block[-1], "  3.0s fake_mod.C03")

    def test_equal_seconds_are_ordered_by_class_name(self) -> None:
        block = shard.slowest_block("ubuntu", 1, 3, 4.0, {"b.B": 2.0, "a.A": 2.0})
        self.assertEqual(block[1:], ["  2.0s a.A", "  2.0s b.B"])

    def test_a_class_is_charged_for_its_setup_gap(self) -> None:
        # Time between one test ending and the next ending, which includes setUpClass of the
        # next class, is charged to the class that owns the test that just finished.
        clock = FakeClock()
        calls: list[str] = []

        class Probe(unittest.TestCase):
            @classmethod
            def setUpClass(cls) -> None:
                clock.advance(7.0)

            def test_one(self) -> None:
                clock.advance(1.0)
                calls.append("ran")

        Probe.__module__ = "fake_mod"
        Probe.__qualname__ = "Probe"
        result = shard.ClassTimingResult(io.StringIO(), True, 0, clock=clock)
        result.startTestRun()
        unittest.TestSuite([Probe("test_one")]).run(result)
        result.stopTestRun()
        self.assertEqual(calls, ["ran"])
        self.assertEqual(result.class_seconds, {"fake_mod.Probe": 8.0})

    def test_class_teardown_is_charged_to_its_owning_class(self) -> None:
        # r2 blocker B2: CleanupHeavy's tearDownClass runs when the next class starts, so it was
        # charged to Quick (51 s) and the report blamed the wrong class.
        _, out = _run_fake_shard(
            [("CleanupHeavy", 1.0), ("Quick", 1.0)], fixtures={"CleanupHeavy": {"teardown": 50.0}}
        )
        lines = out.splitlines()
        start = next(index for index, line in enumerate(lines) if line.startswith("SHARD_SLOWEST"))
        self.assertEqual(
            lines[start + 1 : start + 3], ["  51.0s fake_mod.CleanupHeavy", "  1.0s fake_mod.Quick"]
        )

    def test_the_last_class_teardown_is_charged_to_that_class(self) -> None:
        _, out = _run_fake_shard(
            [("Quick", 1.0), ("CleanupHeavy", 1.0)], fixtures={"CleanupHeavy": {"teardown": 50.0}}
        )
        self.assertIn("  51.0s fake_mod.CleanupHeavy", out.splitlines())
        self.assertIn("  1.0s fake_mod.Quick", out.splitlines())

    def test_class_setup_is_charged_to_the_class_it_sets_up(self) -> None:
        _, out = _run_fake_shard(
            [("Quick", 1.0), ("SetupHeavy", 1.0)], fixtures={"SetupHeavy": {"setup": 30.0}}
        )
        self.assertIn("  31.0s fake_mod.SetupHeavy", out.splitlines())
        self.assertIn("  1.0s fake_mod.Quick", out.splitlines())

    def test_the_timing_suite_overrides_hooks_that_unittest_still_has(self) -> None:
        # ClassTimingSuite wraps unittest's private class/module fixture steps; a CPython that
        # renames one would silently drop the attribution, so it goes red here instead.
        for name in ("_tearDownPreviousClass", "_handleModuleFixture", "_handleModuleTearDown", "_handleClassSetUp"):
            with self.subTest(name=name):
                self.assertTrue(callable(getattr(unittest.TestSuite, name, None)))
                self.assertIn(name, vars(shard.ClassTimingSuite))


class BudgetWarningDuringRunTests(unittest.TestCase):
    """r2 blocker B1: the warning is emitted when the threshold is crossed, not after the run.

    r3 adds where it is emitted (the job's real stdout) and which class it names.
    """

    def test_a_cancelled_shard_has_already_warned_and_still_reports(self) -> None:
        clock = FakeClock()
        out = io.StringIO()
        seen: list[str] = []

        class Cancelled(unittest.TestCase):
            def test_a_long(self) -> None:
                clock.advance(46.0)  # 77 % of the 60 s cap

            def test_b_cancel(self) -> None:
                seen.append(out.getvalue())
                clock.advance(15.0)
                raise KeyboardInterrupt

        Cancelled.__module__ = "fake_mod"
        Cancelled.__qualname__ = "Cancelled"
        tests = [Cancelled("test_a_long"), Cancelled("test_b_cancel")]
        with contextlib.redirect_stdout(out), self.assertRaises(KeyboardInterrupt):
            shard.run_shard(tests, "ubuntu", 2, 8, clock=clock, environ={shard.CAP_ENV: "1"}, stream=io.StringIO())
        self.assertEqual(len(seen), 1)
        self.assertIn("::warning title=Shard budget::shard 2/8 used 77% of the 1 min job cap;", seen[0])
        lines = out.getvalue().splitlines()
        self.assertEqual(sum(line.startswith("::warning") for line in lines), 1, out.getvalue())
        self.assertEqual(sum(line.startswith("SHARD_BUDGET_WARN") for line in lines), 1)
        self.assertIn("SHARD_SLOWEST profile=ubuntu shard=2/8 total=61.0s", lines)

    def test_the_watch_warns_once_at_the_moment_the_cap_share_is_crossed(self) -> None:
        clock = FakeClock()
        result = shard.ClassTimingResult(io.StringIO(), True, 0, clock=clock)
        watch = shard.BudgetWatch("ubuntu", 2, 8, 1.0, 0.0, clock, result.snapshot)
        out = io.StringIO()
        result.startTestRun()
        result.startTest(_fake_case(clock, "Slow", 0.0))
        with contextlib.redirect_stdout(out):
            clock.advance(44.0)
            watch.check()
            self.assertEqual(out.getvalue(), "")
            clock.advance(2.0)  # 46 s of a 60 s cap, still inside the running test
            watch.check()
            clock.advance(5.0)
            watch.check()
        lines = out.getvalue().splitlines()
        self.assertEqual(len(lines), 2, out.getvalue())
        self.assertIn("used 77% of the 1 min job cap; slowest class fake_mod.Slow 46.0s", lines[0])

    def test_the_poll_thread_warns_while_a_test_is_still_running(self) -> None:
        begin = time.monotonic() - 100.0  # already past 75 % of a 1 min cap
        watch = shard.BudgetWatch("ubuntu", 1, 3, 1.0, begin, time.monotonic, lambda: {"a.A": 1.0}, poll_seconds=0.01)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            watch.start()
            deadline = time.monotonic() + 10.0
            while not watch.warned and time.monotonic() < deadline:
                time.sleep(0.01)
            watch.stop()
        self.assertTrue(watch.warned)
        self.assertIn("::warning title=Shard budget::", out.getvalue())

    # r3 blockers F1 (warning swallowed by a test's redirect_stdout) and F2 (setUpModule time).
    def test_a_warning_fired_inside_a_tests_redirect_stdout_reaches_the_real_stdout(self) -> None:
        clock = FakeClock()
        real = io.StringIO()
        captured = io.StringIO()

        class Quiet(unittest.TestCase):
            def test_a_long(self) -> None:
                clock.advance(44.0)  # 73 % of the 60 s cap

            def test_b_capturing(self) -> None:
                with contextlib.redirect_stdout(captured):
                    clock.advance(12.0)  # crosses 75 % while sys.stdout is `captured`
                    _wait_until(lambda: "SHARD_BUDGET_WARN" in real.getvalue() + captured.getvalue())

        Quiet.__module__ = "fake_mod"
        Quiet.__qualname__ = "Quiet"
        tests = [Quiet("test_a_long"), Quiet("test_b_capturing")]
        with contextlib.redirect_stdout(real):
            code = shard.run_shard(
                tests, "ubuntu", 2, 8, clock=clock, environ={shard.CAP_ENV: "1"}, stream=io.StringIO(), poll_seconds=0.01
            )
        self.assertEqual(code, 0)
        self.assertEqual(captured.getvalue(), "", "the budget warning must not land in a test's captured stdout")
        lines = real.getvalue().splitlines()
        self.assertEqual(sum(line.startswith("::warning") for line in lines), 1, real.getvalue())
        self.assertEqual(sum(line.startswith("SHARD_BUDGET_WARN") for line in lines), 1, real.getvalue())
        self.assertTrue(any(line.startswith("SHARD_SLOWEST") for line in lines))

    def test_setup_module_time_is_charged_to_the_upcoming_class_in_the_warning(self) -> None:
        clock = FakeClock()
        out = io.StringIO()
        previous_module = types.ModuleType("key_previous")
        next_module = types.ModuleType("key_next")

        def set_up_module() -> None:
            clock.advance(46.0)  # 77 % of the 60 s cap, spent in the NEXT module's setUpModule
            _wait_until(lambda: "SHARD_BUDGET_WARN" in out.getvalue())

        next_module.setUpModule = set_up_module  # type: ignore[attr-defined]

        def make(module: str, name: str, seconds: float) -> unittest.TestCase:
            def test_it(self: unittest.TestCase) -> None:
                clock.advance(seconds)

            cls = type(name, (unittest.TestCase,), {"test_it": test_it, "__module__": module})
            return cls("test_it")

        tests = [make("key_previous", "Quick", 1.0), make("key_next", "SetupHeavy", 1.0)]
        with mock.patch.dict(sys.modules, {"key_previous": previous_module, "key_next": next_module}):
            with contextlib.redirect_stdout(out):
                shard.run_shard(
                    tests, "ubuntu", 2, 8, clock=clock, environ={shard.CAP_ENV: "1"}, stream=io.StringIO(), poll_seconds=0.01
                )
        lines = out.getvalue().splitlines()
        annotation = [line for line in lines if line.startswith("::warning")]
        self.assertEqual(len(annotation), 1, out.getvalue())
        self.assertIn("slowest class key_next.SetupHeavy 46.0s", annotation[0])
        self.assertNotIn("key_previous.Quick", annotation[0])
        self.assertIn("  47.0s key_next.SetupHeavy", lines)
        self.assertIn("  1.0s key_previous.Quick", lines)


class JobStartOriginTests(unittest.TestCase):
    """CI-SHARD-BUDGET-WARN-JOB-ELAPSED-1: the budget clock can start at the runner's job start.

    ``main()`` starts after checkout, pip and --verify-partition, so a shard with 2 minutes of
    setup used to warn at 82 % of its cap instead of 75 %. ``CI_SHARD_JOB_START_EPOCH`` (exported
    by the workflow's first step) moves the origin to the job start; ``main()`` stays the fallback.
    """

    def _warning_lines(self, out: str) -> tuple[list[str], list[str]]:
        lines = out.splitlines()
        return (
            [line for line in lines if line.startswith("::warning")],
            [line for line in lines if line.startswith("SHARD_BUDGET_WARN")],
        )

    def test_setup_time_before_main_counts_toward_the_warning(self) -> None:
        # 1 min cap: the tests use 20 s (33 %), the job started 30 s before run_shard (real clock).
        env = {shard.CAP_ENV: "1", shard.JOB_START_ENV: str(time.time() - 30.0)}
        code, out = _run_fake_shard([("Slow", 20.0)], environ=env)
        annotation, record = self._warning_lines(out)
        self.assertEqual(code, 0)
        self.assertEqual(len(annotation), 1, out)
        self.assertEqual(len(record), 1, out)
        self.assertRegex(annotation[0], r"used (8\d)% of the 1 min job cap")
        self.assertIn("origin=job_start", record[0])
        self.assertIn("clock origin job_start", annotation[0])

    def test_the_same_run_without_the_epoch_does_not_warn(self) -> None:
        _, out = _run_fake_shard([("Slow", 20.0)], environ={shard.CAP_ENV: "1"})
        self.assertNotIn("SHARD_BUDGET_WARN", out)

    def test_two_minutes_of_ubuntu_setup_warns_at_75_percent_of_the_job_not_82(self) -> None:
        # The card's example: 30 min cap, 2 min of setup. 21 min of tests is 70 % of the cap, 76.7 % of the job.
        env = {shard.JOB_START_ENV: "1000"}
        code, out = _run_fake_shard([("Slow", 21 * 60.0)], environ=env, run_kwargs={"wall_clock": lambda: 1120.0})
        annotation, record = self._warning_lines(out)
        self.assertEqual(code, 0)
        self.assertEqual(len(annotation), 1, out)
        self.assertIn("used 77% of the 30 min job cap", annotation[0])
        self.assertIn("origin=job_start", record[0])
        # The class table and its total stay what the tests themselves took.
        self.assertIn("SHARD_SLOWEST profile=ubuntu shard=2/8 total=1260.0s", out.splitlines())

    def test_without_the_epoch_main_is_the_origin_and_says_so(self) -> None:
        _, out = _run_fake_shard([("Slow", 46.0)], environ={shard.CAP_ENV: "1"})
        annotation, record = self._warning_lines(out)
        self.assertIn("used 77% of the 1 min job cap", annotation[0])
        self.assertIn("origin=main", record[0])
        self.assertNotIn("origin=main_invalid_job_start", record[0])
        self.assertIn("clock origin main", annotation[0])

    def test_an_unbelievable_epoch_falls_back_to_main_and_still_warns(self) -> None:
        now = time.time()
        bad = ["nan", "inf", "-inf", "1e1000", "abc", "", "0", "-5", str(now + 3600), str(now - 3600), str(now * 1000)]
        for raw in bad:
            with self.subTest(raw=raw):
                code, out = _run_fake_shard([("Slow", 46.0)], environ={shard.CAP_ENV: "1", shard.JOB_START_ENV: raw})
                annotation, record = self._warning_lines(out)
                self.assertEqual(code, 0)
                self.assertEqual(len(annotation), 1, out)
                self.assertIn("used 77% of the 1 min job cap", annotation[0])
                self.assertIn("origin=main_invalid_job_start", record[0])

    def test_an_epoch_after_main_started_is_not_believed(self) -> None:
        # main began 100 s ago on the monotonic clock; a job start only 10 s ago cannot be right.
        clock = FakeClock()
        clock.advance(100.0)
        tests = [_fake_case(clock, "Slow", 46.0)]
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            shard.run_shard(
                tests,
                "ubuntu",
                2,
                8,
                clock=clock,
                environ={shard.CAP_ENV: "1", shard.JOB_START_ENV: "990"},
                stream=io.StringIO(),
                started=0.0,
                wall_clock=lambda: 1000.0,
            )
        annotation, record = self._warning_lines(out.getvalue())
        self.assertEqual(len(annotation), 1, out.getvalue())
        self.assertIn("origin=main_invalid_job_start", record[0])

    def test_job_elapsed_seconds_accepts_a_sane_epoch_only(self) -> None:
        self.assertEqual(shard.job_elapsed_seconds({shard.JOB_START_ENV: "1000"}, 1120.0, 30.0), 120.0)
        self.assertEqual(shard.job_elapsed_seconds({shard.JOB_START_ENV: "1000.5"}, 1120.5, 30.0), 120.0)
        self.assertIsNone(shard.job_elapsed_seconds({}, 1120.0, 30.0))
        self.assertIsNone(shard.job_elapsed_seconds({shard.JOB_START_ENV: "1121"}, 1120.0, 30.0), "future")
        limit = (30.0 + shard.JOB_START_MARGIN_MINUTES) * 60
        self.assertEqual(shard.job_elapsed_seconds({shard.JOB_START_ENV: "0"}, limit, 30.0), limit)
        self.assertIsNone(shard.job_elapsed_seconds({shard.JOB_START_ENV: "0"}, limit + 1, 30.0), "older than cap + margin")
        for raw in ("nan", "inf", "-inf", "1e1000", "abc", ""):
            with self.subTest(raw=raw):
                self.assertIsNone(shard.job_elapsed_seconds({shard.JOB_START_ENV: raw}, 1120.0, 30.0))

    def test_the_budget_warning_line_carries_its_origin(self) -> None:
        lines = shard.budget_warning("ubuntu", 1, 3, 100.0, {"a.A": 1.0}, 1.0, origin="job_start")
        self.assertTrue(lines[0].endswith("clock origin job_start"), lines[0])
        self.assertTrue(lines[1].endswith("origin=job_start"), lines[1])
        self.assertEqual(shard.budget_warning("ubuntu", 1, 3, 100.0, {"a.A": 1.0}, 1.0)[1].split()[-1], "origin=main")


class ShardExitCodeTests(unittest.TestCase):
    def test_a_failing_test_still_exits_one(self) -> None:
        code, out = _run_fake_shard([("Slow", 1.0)], fail=True)
        self.assertEqual(code, 1)
        self.assertIn("SHARD_SLOWEST", out)

    def test_a_failing_test_over_budget_still_exits_one(self) -> None:
        code, out = _run_fake_shard([("Slow", 1700.0)], fail=True)
        self.assertEqual(code, 1)
        self.assertIn("SHARD_BUDGET_WARN", out)

    def test_a_passing_test_over_budget_still_exits_zero(self) -> None:
        code, _ = _run_fake_shard([("Slow", 1700.0)])
        self.assertEqual(code, 0)

    def test_no_tests_ran_still_exits_five(self) -> None:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            code = shard.run_shard([], "ubuntu", 1, 3, clock=FakeClock(), environ={}, stream=io.StringIO())
        self.assertEqual(code, 5)


class TimingsTests(unittest.TestCase):
    LOG = (
        "2026-10-04T00:00:00.0000000Z started\n"
        "2026-10-04T00:00:10.5000000Z test_a (tools.repo_hygiene.test_x.AlphaTests.test_a) ... ok\n"
        "2026-10-04T00:00:12.0000000Z test_b (tools.repo_hygiene.test_x.AlphaTests.test_b) ... ok\n"
        "2026-10-04T00:00:20.0000000Z test_c (tools.repo_hygiene.test_x.BetaTests.test_c) ... skipped 'no'\n"
        "2026-10-04T00:00:21.0000000Z unrelated (somewhere.else.Tests.unrelated) ... ok\n"
        "garbage without a stamp\n"
    )

    def test_seconds_are_the_gap_to_the_previous_stamped_line_per_class(self) -> None:
        self.assertEqual(
            timings.class_seconds(self.LOG),
            {"tools.repo_hygiene.test_x.AlphaTests": 12.0, "tools.repo_hygiene.test_x.BetaTests": 8.0},
        )

    def test_a_test_with_a_docstring_is_counted_to_its_class(self) -> None:
        # unittest -v prints the id on one line and "<docstring line> ... ok" on the next.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.AlphaTests.test_a)\n"
            "2026-10-04T00:00:04.5000000Z the docstring first line ... ok\n"
            "2026-10-04T00:00:04.5000000Z test_b (tools.repo_hygiene.test_x.BetaTests.test_b)\n"
            "2026-10-04T00:00:05.0000000Z another docstring ... FAIL\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.AlphaTests": 4.5, "tools.repo_hygiene.test_x.BetaTests": 0.5},
        )

    def test_the_time_before_a_classs_first_docstring_test_is_its_own(self) -> None:
        # adversary r2 A1 on CI-WINDOWS-UNITTEST-SHARD-HEADROOM-2: unittest -v prints a docstring
        # test's id line when the test STARTS, so the gap from the previous stamped line to it is
        # the class's setUpClass (187.5 s for CorePartitionGeneratorTests, run 42021571373: the
        # class weighed 128.2 s here and 316.2 s in the job's own SHARD_SLOWEST). That gap is
        # charged to the class, as for a plain one-line test.
        log = (
            "2026-10-04T00:00:00.0000000Z test_z (tools.repo_hygiene.test_x.PriorTests.test_z) ... ok\n"
            "2026-10-04T00:03:08.0000000Z test_a (tools.repo_hygiene.test_x.FixtureTests.test_a)\n"
            "2026-10-04T00:03:29.0000000Z the docstring first line ... ok\n"
            "2026-10-04T00:03:30.0000000Z test_b (tools.repo_hygiene.test_x.FixtureTests.test_b)\n"
            "2026-10-04T00:03:31.0000000Z another docstring ... ok\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.FixtureTests": 211.0})

    def test_the_tools_own_slowest_figure_replaces_the_gap_estimate(self) -> None:
        # adversary r2 A1 sibling: lines a class logs without a result hide its time from the gaps
        # (CandidateAcceptanceTests: 8.8 s here, 62.7 s in its job's SHARD_SLOWEST). The tool's own
        # per-class figure is exact, so it replaces the gap estimate in both directions (r3: a floor
        # kept a gap that charged a neighbour's teardown to the class, see the next test).
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:09.0000000Z test_a (tools.repo_hygiene.test_x.Quiet.test_a) ... ok\n"
            "2026-10-04T00:00:10.0000000Z test_b (tools.repo_hygiene.test_x.Loud.test_b) ... ok\n"
            "2026-10-04T00:00:11.0000000Z OK\n"
            "2026-10-04T00:00:11.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=70.0s\n"
            "2026-10-04T00:00:11.0000000Z   62.7s tools.repo_hygiene.test_x.Loud\n"
            "2026-10-04T00:00:11.0000000Z   3.0s tools.repo_hygiene.test_x.Quiet\n"
            "2026-10-04T00:00:11.0000000Z   2.0s somewhere.else.Tests\n"
            "2026-10-04T00:00:12.0000000Z the block ended\n"
            "2026-10-04T00:00:12.0000000Z   99.0s tools.repo_hygiene.test_x.NotInTheBlock\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.Quiet": 3.0, "tools.repo_hygiene.test_x.Loud": 62.7},
        )

    def test_a_classs_teardown_is_not_charged_to_the_next_docstring_class(self) -> None:
        # adversary r2 pass 3 A1 on CI-WINDOWS-UNITTEST-SHARD-HEADROOM-2: A = a 1 s test then a 100 s
        # tearDownClass (silent), B = a 1 s docstring test. The gap estimate gives B the 100 s as its
        # setUpClass (B = 101.0, A's teardown counted twice); both classes are in the job's own
        # SHARD_SLOWEST, whose figure is exact: A = 101.0, B = 1.0.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:01:41.0000000Z test_b (tools.repo_hygiene.test_x.B.test_b)\n"
            "2026-10-04T00:01:42.0000000Z the docstring first line ... ok\n"
            "2026-10-04T00:01:42.0000000Z OK\n"
            "2026-10-04T00:01:42.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=102.0s\n"
            "2026-10-04T00:01:42.0000000Z  101.0s tools.repo_hygiene.test_x.A\n"
            "2026-10-04T00:01:42.0000000Z    1.0s tools.repo_hygiene.test_x.B\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.A": 101.0, "tools.repo_hygiene.test_x.B": 1.0},
        )

    def test_an_unnamed_class_is_capped_at_the_slowest_blocks_smallest_figure(self) -> None:
        # adversary r3 pass 4 A1 on CI-WINDOWS-UNITTEST-SHARD-HEADROOM-2: A = a 1 s test then a silent
        # 100 s tearDownClass, B = a 1 s docstring test that the block omits (nine C classes of 2 s
        # fill the top ten with A). B's gap estimate is 101.0 (A's teardown charged again as B's
        # setUpClass), yet a class outside the top ten cannot have run longer than the block's
        # smallest figure (2.0 s), so that is B's ceiling and the job no longer sums to 220 s.
        lines = [
            "2026-10-04T00:00:00.0000000Z started",
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok",
            "2026-10-04T00:01:41.0000000Z test_b (tools.repo_hygiene.test_x.B.test_b)",
            "2026-10-04T00:01:42.0000000Z the docstring first line ... ok",
        ]
        for i in range(9):
            at = 104 + 2 * i
            lines.append(f"2026-10-04T00:{at // 60:02d}:{at % 60:02d}.0000000Z test_c (tools.repo_hygiene.test_x.C{i}.test_c) ... ok")
        lines.append("2026-10-04T00:02:00.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=120.0s")
        lines.append("2026-10-04T00:02:00.0000000Z  101.0s tools.repo_hygiene.test_x.A")
        lines.extend(f"2026-10-04T00:02:00.0000000Z    2.0s tools.repo_hygiene.test_x.C{i}" for i in range(9))
        got = timings.class_seconds("\n".join(lines) + "\n")
        self.assertEqual(got["tools.repo_hygiene.test_x.B"], 2.0)
        self.assertEqual(got["tools.repo_hygiene.test_x.A"], 101.0)
        self.assertLessEqual(sum(got.values()), 101.0 + 2.0 * 10)

    def test_a_log_with_two_slowest_blocks_is_read_by_its_gaps_alone(self) -> None:
        # adversary r3 pass 5 A1: the sums are per job log and a job log holds one SHARD_SLOWEST block (all
        # 130 hosted windows logs do). Two blocks mean concatenated or foreign output, whose figures
        # are neither this job's nor each other's, so none is used: the last block's A = 1.0 must not
        # replace the 101.0 the gaps accumulated.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:01:40.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:01:40.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=100.0s\n"
            "2026-10-04T00:01:40.0000000Z   100.0s tools.repo_hygiene.test_x.A\n"
            "2026-10-04T00:01:40.0000000Z started\n"
            "2026-10-04T00:01:41.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:01:41.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=1.0s\n"
            "2026-10-04T00:01:41.0000000Z   1.0s tools.repo_hygiene.test_x.A\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.A": 101.0})

    def test_an_empty_slowest_block_gives_another_block_no_ceiling_over_its_classes(self) -> None:
        # adversary r3 pass 5 A2: the second block is empty, so the first block's 1.0 s minimum must
        # not cap B (100 s by the gaps). Two blocks: no SHARD_SLOWEST figure is used at all.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:00:01.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=1.0s\n"
            "2026-10-04T00:00:01.0000000Z   1.0s tools.repo_hygiene.test_x.A\n"
            "2026-10-04T00:00:01.0000000Z started\n"
            "2026-10-04T00:01:41.0000000Z test_b (tools.repo_hygiene.test_x.B.test_b) ... ok\n"
            "2026-10-04T00:01:41.0000000Z SHARD_SLOWEST profile=windows shard=2/7 total=100.0s\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.A": 1.0, "tools.repo_hygiene.test_x.B": 100.0},
        )

    def test_unittests_stderr_summary_between_the_header_and_the_rows_does_not_end_the_block(self) -> None:
        # adversary r3 pass 6 A1: hosted run 41960424018, heavy part 4: the stderr summary lines reach
        # the log between the stdout header and its rows (blank line, "OK"). The block is still read.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:05.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:00:05.0000000Z Ran 1 test in 5.000s\n"
            "2026-10-04T00:00:05.0000000Z SHARD_SLOWEST profile=windows shard=4/6 total=5.0s\n"
            "2026-10-04T00:00:05.0000000Z \n"
            "2026-10-04T00:00:05.0000000Z OK\n"
            "2026-10-04T00:00:05.0000000Z   9.0s tools.repo_hygiene.test_x.A\n"
            "2026-10-04T00:00:05.0000000Z OK (skipped=1)\n"
            "2026-10-04T00:00:05.0000000Z   2.0s somewhere.else.Tests\n"
            "2026-10-04T00:00:06.0000000Z Post job cleanup.\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.A": 9.0})

    def test_unittests_ran_line_and_dash_separator_inside_the_block_do_not_end_it(self) -> None:
        # adversary r4 A1: the rest of unittest's stderr summary (the 70-dash separator and the
        # "Ran N tests in Xs" line) can sit between the header and the rows too. The block is read.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:05.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:00:09.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=9.0s\n"
            "2026-10-04T00:00:09.0000000Z Ran 1 test in 9.000s\n"
            "2026-10-04T00:00:09.0000000Z \n"
            "2026-10-04T00:00:09.0000000Z OK\n"
            "2026-10-04T00:00:09.0000000Z    9.0s tools.repo_hygiene.test_x.A\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.A": 9.0})
        dashed = log.replace(
            "Ran 1 test in 9.000s\n", "----------------------------------------------------------------------\n"
            "2026-10-04T00:00:09.0000000Z Ran 1 test in 9.000s\n"
        )
        self.assertEqual(timings.class_seconds(dashed), {"tools.repo_hygiene.test_x.A": 9.0})
        # ... and a class named twice across such a line still makes the block unusable (gap-only 5.0).
        twice = log + (
            "2026-10-04T00:00:09.0000000Z Ran 2 tests in 9.000s\n"
            "2026-10-04T00:00:09.0000000Z    1.0s tools.repo_hygiene.test_x.A\n"
        )
        self.assertEqual(timings.class_seconds(twice), {"tools.repo_hygiene.test_x.A": 5.0})

    def test_a_malformed_row_between_rows_neither_ends_the_block_nor_hides_a_repeated_class(self) -> None:
        # adversary r3 pass 6 A1: "1.2.3s" is not a measurement but it is a row, so the scan goes on
        # and sees class A named twice, which makes the block unusable (gap-only A = 5.0).
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:05.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:00:05.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=5.0s\n"
            "2026-10-04T00:00:05.0000000Z   9.0s tools.repo_hygiene.test_x.A\n"
            "2026-10-04T00:00:05.0000000Z   1.2.3s ignored.Row\n"
            "2026-10-04T00:00:05.0000000Z   1.0s tools.repo_hygiene.test_x.A\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.A": 5.0})

    def test_a_class_with_an_unreadable_row_is_not_capped_at_the_blocks_smallest_figure(self) -> None:
        # The unreadable row names a top-ten class, which a ceiling for classes OUTSIDE the top ten
        # must not lower: its gap estimate (50 s) stands, the readable row of C is exact.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:50.0000000Z test_u (tools.repo_hygiene.test_x.U.test_u) ... ok\n"
            "2026-10-04T00:00:52.0000000Z test_c (tools.repo_hygiene.test_x.C.test_c) ... ok\n"
            "2026-10-04T00:00:52.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=52.0s\n"
            "2026-10-04T00:00:52.0000000Z   2.0s tools.repo_hygiene.test_x.C\n"
            "2026-10-04T00:00:52.0000000Z   1.2.3s tools.repo_hygiene.test_x.U\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.U": 50.0, "tools.repo_hygiene.test_x.C": 2.0},
        )

    def test_a_class_named_twice_in_the_slowest_block_makes_the_block_unusable(self) -> None:
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:05.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:00:05.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=5.0s\n"
            "2026-10-04T00:00:05.0000000Z   9.0s tools.repo_hygiene.test_x.A\n"
            "2026-10-04T00:00:05.0000000Z   1.0s tools.repo_hygiene.test_x.A\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.A": 5.0})

    def test_an_unnamed_class_below_the_ceiling_keeps_its_gap_estimate(self) -> None:
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.Quiet.test_a) ... ok\n"
            "2026-10-04T00:00:11.0000000Z test_b (tools.repo_hygiene.test_x.Named.test_b) ... ok\n"
            "2026-10-04T00:00:11.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=11.0s\n"
            "2026-10-04T00:00:11.0000000Z   10.0s tools.repo_hygiene.test_x.Named\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.Quiet": 1.0, "tools.repo_hygiene.test_x.Named": 10.0},
        )

    def test_a_class_outside_the_slowest_block_keeps_its_gap_estimate(self) -> None:
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:04.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:00:09.0000000Z test_b (tools.repo_hygiene.test_x.B.test_b) ... ok\n"
            "2026-10-04T00:00:09.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=9.0s\n"
            "2026-10-04T00:00:09.0000000Z    5.0s tools.repo_hygiene.test_x.B\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.A": 4.0, "tools.repo_hygiene.test_x.B": 5.0},
        )

    def test_a_slowest_row_of_hundreds_of_digits_is_not_a_measurement(self) -> None:
        # adversary r2 pass 3 A2: float("9" * 400) is inf, which would poison the class's table row.
        # The runner prints one decimal, so a row is at most 7 integer digits; anything longer is
        # ignored and the gap estimate stands.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:02.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:00:02.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=2.0s\n"
            + "2026-10-04T00:00:02.0000000Z   " + "9" * 400 + "s tools.repo_hygiene.test_x.A\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.A": 2.0})
        for value in timings.class_seconds(log).values():
            self.assertLess(value, float("inf"))

    def test_a_docstring_id_line_with_no_earlier_stamped_line_starts_the_clock(self) -> None:
        # adversary r2 pass 2 A1: the id line is the first stamped line (a log cut after the setup
        # steps), so there is no previous line to charge from; the test keeps head -> result.
        log = (
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a)\n"
            "2026-10-04T00:00:04.0000000Z doc ... ok\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.A": 3.0})

    def test_a_docstring_id_line_stamped_before_the_previous_line_keeps_head_to_result(self) -> None:
        # adversary r2 pass 2 A1: stamps out of order (interleaved job output); a negative gap is not
        # a setUpClass, so the clock restarts at the id line instead of clamping the test to 0 s.
        log = (
            "2026-10-04T00:00:03.0000000Z test_p (tools.repo_hygiene.test_x.P.test_p) ... ok\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a)\n"
            "2026-10-04T00:00:02.0000000Z doc ... ok\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.A": 1.0})

    def test_a_malformed_slowest_row_is_not_a_measurement(self) -> None:
        # adversary r2 pass 2 A2: "1.2.3s" matched the row pattern and raised ValueError in float().
        log = (
            "2026-10-04T00:00:00.0000000Z SHARD_SLOWEST profile=windows shard=1/7 total=1.0s\n"
            "2026-10-04T00:00:00.0000000Z   1.2.3s tools.repo_hygiene.test_x.A\n"
        )
        self.assertEqual(timings.class_seconds(log), {})

    def test_a_docstring_test_that_logs_a_line_keeps_its_whole_runtime(self) -> None:
        # CoS on #449: a stamped line between the id line and "<docstring> ... ok" (a logged
        # warning) cleared the pending test, so its result line was never counted. The test
        # keeps previous line -> result, the warning's line included; only a new id line replaces it
        # (and that replacement restarts the clock at the new id line).
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.AlphaTests.test_a)\n"
            "2026-10-04T00:00:03.0000000Z WARNING: something the test logged\n"
            "2026-10-04T00:00:06.0000000Z the docstring first line ... ok\n"
            "2026-10-04T00:00:06.0000000Z test_b (tools.repo_hygiene.test_x.BetaTests.test_b)\n"
            "2026-10-04T00:00:07.0000000Z WARNING: logged by a test whose id line is replaced\n"
            "2026-10-04T00:00:08.0000000Z test_c (tools.repo_hygiene.test_x.GammaTests.test_c)\n"
            "2026-10-04T00:00:09.5000000Z another docstring ... ok\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.AlphaTests": 6.0, "tools.repo_hygiene.test_x.GammaTests": 1.5},
        )

    def test_an_unexpected_success_docstring_test_clears_pending(self) -> None:
        # fable r1-p1 on #629: "unexpected success" is a result line too. Left unmatched it
        # never cleared the pending test, so test_a went uncounted.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a)\n"
            "2026-10-04T00:00:03.0000000Z x ... unexpected success\n"
            "2026-10-04T00:00:04.0000000Z test_b (tools.repo_hygiene.test_x.B.test_b)\n"
            "2026-10-04T00:00:05.0000000Z y ... ok\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.A": 3.0, "tools.repo_hygiene.test_x.B": 2.0},
        )

    def test_a_one_line_unexpected_success_is_counted_to_its_class(self) -> None:
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:03.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... unexpected success\n"
            "2026-10-04T00:00:04.0000000Z test_b (tools.repo_hygiene.test_x.B.test_b) ... ok\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.A": 3.0, "tools.repo_hygiene.test_x.B": 1.0},
        )

    def test_a_pending_test_that_never_printed_a_result_keeps_its_interval(self) -> None:
        # fable on #629: a docstring id line, then a plain "... ok" line with no result line
        # for the first test (crash, interleaved output). The plain line closes the pending
        # test: previous line -> plain line is charged to the PENDING class, as for a result line, and
        # the plain test is not charged (its own time is not separable from the pending one's).
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a)\n"
            "2026-10-04T00:00:05.0000000Z test_b (tools.repo_hygiene.test_x.B.test_b) ... ok\n"
            "2026-10-04T00:00:06.0000000Z test_c (tools.repo_hygiene.test_x.C.test_c) ... ok\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.A": 5.0, "tools.repo_hygiene.test_x.C": 1.0},
        )

    def test_a_logged_line_shaped_like_an_id_head_is_not_a_pending_test(self) -> None:
        # Dot R18 on #634: "Running (1.2)" matches DOC_HEAD's shape. It set pending to "1.2",
        # so the next plain result was charged to that foreign id and dropped. Only a head
        # whose id is under KEY_PREFIX, or whose displayed name is the id's last component,
        # is a test; any other line is an ordinary logged line.
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a) ... ok\n"
            "2026-10-04T00:00:03.0000000Z Running (1.2)\n"
            "2026-10-04T00:00:06.0000000Z test_b (tools.repo_hygiene.test_x.B.test_b) ... ok\n"
        )
        self.assertEqual(
            timings.class_seconds(log),
            {"tools.repo_hygiene.test_x.A": 1.0, "tools.repo_hygiene.test_x.B": 3.0},
        )

    def test_a_logged_id_shaped_line_does_not_replace_a_pending_docstring_test(self) -> None:
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z test_a (tools.repo_hygiene.test_x.A.test_a)\n"
            "2026-10-04T00:00:03.0000000Z Running (1.2)\n"
            "2026-10-04T00:00:06.0000000Z the docstring first line ... ok\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.A": 6.0})

    def test_a_docstring_head_outside_the_key_prefix_is_still_pending(self) -> None:
        # The displayed name equals the id's last component, so this is a real test whose
        # class is merely not ours: its result line must still close it (and is dropped).
        log = (
            "2026-10-04T00:00:00.0000000Z started\n"
            "2026-10-04T00:00:01.0000000Z unrelated (somewhere.else.Tests.unrelated)\n"
            "2026-10-04T00:00:04.0000000Z the docstring first line ... ok\n"
            "2026-10-04T00:00:05.0000000Z test_b (tools.repo_hygiene.test_x.B.test_b) ... ok\n"
        )
        self.assertEqual(timings.class_seconds(log), {"tools.repo_hygiene.test_x.B": 1.0})

    def test_average_is_over_the_jobs_that_ran_the_class(self) -> None:
        self.assertEqual(
            timings.average([{"a.A": 10.0, "b.B": 4.0}, {"a.A": 20.0}]), {"a.A": 15.0, "b.B": 4.0}
        )

    def test_main_writes_a_table_the_shard_tool_can_read(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "job.log"
            log.write_text(self.LOG, encoding="utf-8")
            out = Path(tmp) / "weights.json"
            self.assertEqual(timings.main(["--windows", str(log), "--out", str(out)]), 0)
            self.assertEqual(json.loads(out.read_text(encoding="utf-8"))["schema"], 1)
            self.assertEqual(
                shard.load_weights("windows", out)["tools.repo_hygiene.test_x.AlphaTests"], 12.0
            )
            self.assertEqual(timings.main(["--out", str(out)]), 2)


if __name__ == "__main__":
    unittest.main()
