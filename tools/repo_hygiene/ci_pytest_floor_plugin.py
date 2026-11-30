"""pytest plugin for the runtime test-count floor (CI-HYGIENE-PYTEST-RUN-PIN-1).

Each required pytest step of .github/workflows/tests.yml loads it through its own env
(``PYTEST_ADDOPTS: -p tools.repo_hygiene.ci_pytest_floor_plugin --junitxml=...``). pytest calls
``pytest_runtest_call`` only when a test's call phase runs: never under ``--setup-only`` /
``--setup-plan`` / ``--collect-only``, never for a test skipped at setup, and never for a subtest
(a subtest is a report inside its test's call, not a call of its own). The hook records one user
property on the item, which pytest's junit writer puts on that test's ``<testcase>``;
ci_pytest_count_floor.py counts a test as ran only when its element carries it and no
``<skipped>``. Unloading the plugin marks nothing, so the floor then reads nothing as ran.
"""

from __future__ import annotations

CALL_PROPERTY = "ci-pytest-floor-call"


def pytest_runtest_call(item) -> None:  # noqa: ANN001 (pytest.Item; pytest is not imported here)
    if (CALL_PROPERTY, "1") not in item.user_properties:
        item.user_properties.append((CALL_PROPERTY, "1"))
