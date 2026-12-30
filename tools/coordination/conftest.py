"""Hermetic doctrine brief for every pytest run under tools/coordination.

Composition of an implementer/editing prompt (compose-lane-prompt-core.ps1) is
fail-closed on the doctrine brief: with no fixture it fetches the live bus via
``gh api`` and REFUSES when that fails. That is correct in production and wrong in
a test, where it made every editing-dispatch and fields-card compose test depend
on network plus a ``gh`` token (hosted CI has no GH_TOKEN, so they all refused with
``doctrine-brief-failed`` before reaching the check they exist to prove).

Each test therefore runs with MLV_DOCTRINE_FIXTURE_ROOT pointing at the checked-in
offline tree beside this file. Production is unchanged: nothing outside pytest sets
the variable, and get_doctrine_brief.py REFUSES a fixture unless PYTEST_CURRENT_TEST
is set and the root lies inside tools/coordination/fixtures/ (a stray production
MLV_DOCTRINE_FIXTURE_ROOT therefore fails closed; see NonLiveDoctrineRefusedOutsidePytestTests).
The fail-closed path is still exercised: a test that needs the
no-fixture behaviour removes the variable, and a fixture tree missing a required
file still refuses (both in test_get_doctrine_brief.py).
"""

import importlib.util
from pathlib import Path

import pytest

import fast_git_path

DOCTRINE_FIXTURE_ROOT = Path(__file__).resolve().parent / "fixtures" / "doctrine-offline"

# CI-SHARD8-GUARDRAILS-COST-1: skip Git for Windows' two-process launcher for every git these tests run
# (see fast_git_path.py for the measurement and the MLV_TEST_GIT_LAUNCHER=1 escape hatch).
fast_git_path.install()

_SKIPS = Path(__file__).resolve().parents[1] / "repo_hygiene" / "hosted_windows_skips.py"
_skips_spec = importlib.util.spec_from_file_location("hosted_windows_skips", _SKIPS)
_hosted_windows_skips = importlib.util.module_from_spec(_skips_spec)
_skips_spec.loader.exec_module(_hosted_windows_skips)


def pytest_configure(config):
    # CI-MQ-SELF-HOSTED-RUNNERS-1 r5: a CI run that the machine narrowed, or that runs no test, ends here, not green.
    # UsageError (code 4), not pytest.exit: the --fixtures paths drop the code pytest.exit gives and end with 0.
    refused = _hosted_windows_skips.run_refusal(config.option)
    if refused is not None:
        raise pytest.UsageError(refused)


@pytest.hookimpl(wrapper=True)
def pytest_runtest_makereport(item, call):
    # CI-MQ-SELF-HOSTED-RUNNERS-1 r3: in a Windows CI job a machine-dependent skip is a failure, never a quiet loss of a test.
    return _hosted_windows_skips.fail_machine_skip((yield))


@pytest.hookimpl(wrapper=True)
def pytest_make_collect_report(collector):
    # r4: the same for a module-level skip, which happens during collection and never reaches the hook above.
    return _hosted_windows_skips.fail_machine_skip((yield))


@pytest.fixture(autouse=True)
def _hermetic_doctrine_brief(monkeypatch):
    monkeypatch.setenv("MLV_DOCTRINE_FIXTURE_ROOT", str(DOCTRINE_FIXTURE_ROOT))
