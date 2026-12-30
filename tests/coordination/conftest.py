"""Shared pytest setup for tests/coordination.

CI-SHARD8-GUARDRAILS-COST-1: every test here shells out to git, many through a pwsh script that shells
out to git again. Skip Git for Windows' two-process ``cmd\\git.exe`` launcher so each of those runs the
real ``mingw64\\bin\\git.exe`` directly. The measurement, the reasoning and the
``MLV_TEST_GIT_LAUNCHER=1`` escape hatch are in tools/coordination/fast_git_path.py. This runs at import
time on purpose: test modules call ``shutil.which("git")`` at import, and they are collected after this file.
"""
import importlib.util
import os
from pathlib import Path

import pytest

# CI-SHARD8-GUARDRAILS-COST-2: most tests here start a cold pwsh child (some compile with Add-Type). PowerShell's own startup
# telemetry and update check are work no test needs: MEASURED 2026-11-04 on the hub VM, alternating variants, 25 rounds of
# `pwsh -NoProfile -Command exit 0`: median 0.380 s -> 0.362 s; with an Add-Type compile: 1.063 s -> 0.929 s. The children
# inherit this process's environment. setdefault: a caller that sets either variable keeps its own value.
os.environ.setdefault("POWERSHELL_TELEMETRY_OPTOUT", "1")
os.environ.setdefault("POWERSHELL_UPDATECHECK", "Off")

_FAST_GIT = Path(__file__).resolve().parents[2] / "tools" / "coordination" / "fast_git_path.py"
_spec = importlib.util.spec_from_file_location("fast_git_path", _FAST_GIT)
_fast_git_path = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_fast_git_path)
_fast_git_path.install()

_SKIPS = Path(__file__).resolve().parents[2] / "tools" / "repo_hygiene" / "hosted_windows_skips.py"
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
