"""Shared pytest setup for tests/docs."""
import importlib.util
from pathlib import Path

import pytest

_SKIPS = Path(__file__).resolve().parents[2] / "tools" / "repo_hygiene" / "hosted_windows_skips.py"
_skips_spec = importlib.util.spec_from_file_location("hosted_windows_skips", _SKIPS)
_hosted_windows_skips = importlib.util.module_from_spec(_skips_spec)
_skips_spec.loader.exec_module(_hosted_windows_skips)


@pytest.hookimpl(wrapper=True)
def pytest_runtest_makereport(item, call):
    # CI-MQ-SELF-HOSTED-RUNNERS-1 r3: in a Windows CI job a machine-dependent skip is a failure, never a quiet loss of a test.
    return _hosted_windows_skips.fail_machine_skip((yield))


@pytest.hookimpl(wrapper=True)
def pytest_make_collect_report(collector):
    # r4: the same for a module-level skip, which happens during collection and never reaches the hook above.
    return _hosted_windows_skips.fail_machine_skip((yield))
