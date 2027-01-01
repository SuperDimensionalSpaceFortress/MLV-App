"""Skips that depend on the MACHINE must not hide a test from a required Windows check.

CI-MQ-SELF-HOSTED-RUNNERS-1 r3 (sol r2 blocker 3 and its sibling sweep). The nine Windows jobs of
.github/workflows/tests.yml are prepared for a self-hosted machine. Many tests skip when the machine lacks
something: a drive letter, a symlink privilege, 8.3 names, node on PATH. A hosted Windows runner has
all of it, so those tests run there; a self-hosted runner without it would skip them and the required
check would stay green with fewer tests.

``MACHINE_SKIPS`` lists the text of every such skip that did NOT happen in the hosted Windows jobs of
runs 51926877827 (pull_request), 51928445772 and 51901725865 (merge_group). In a GitHub Actions job on
Windows a skip whose reason holds one of these texts is a FAILURE that names what the runner lacks.
Everywhere else (a developer machine, a lane, the ubuntu jobs) it stays a skip.

Two readers: ``ci_unittest_shard.ClassTimingResult`` for the unittest shards and parts, and the
conftest.py files of tests/coordination, tests/docs and tools/coordination for the pytest jobs.

r5: those conftest.py files also refuse, in GitHub Actions on any OS, a run that a handed-down variable
narrows or that runs no test (``run_refusal``).

Not listed, on purpose: a skip that also happens on a hosted runner (Pillow, the doctrine bus, POSIX
rows), and a skip that is a timing or network verdict (EXIT_HOLD_INCONCLUSIVE, PRECONDITION_UNMET, an
agent double that started late), which is not certain to run on any machine.
"""

from __future__ import annotations

import os
import sys
from collections.abc import Mapping

MARKER = "WINDOWS_CI_MACHINE_SKIP"

_TOOL = "the tool named in the reason, on the PATH of the runner's account"
_PWSH = "PowerShell 7 (pwsh) on the PATH of the runner's account"
_LINK = "an account that may create symbolic links and junctions (Developer Mode or elevated)"
_SHORT = "8.3 short names on the volume that holds TEMP"
_DRIVE = "at least one free drive letter, and subst"
_SHARE = "the loopback administrative share (\\\\localhost\\C$), reachable and writable by the runner's account"
_ACL = "an account whose own icacls deny entries take effect, with USERNAME set"
_PATHS = "TEMP on a local drive letter, short, and outside any .claude-state directory"
_CASE = "an account that may run fsutil file setCaseSensitiveInfo (elevated)"

# (text of the skip reason, what the runner needs). A plain substring, never a pattern.
MACHINE_SKIPS: tuple[tuple[str, str], ...] = (
    ("is not on PATH", _TOOL),
    ("pwsh not on PATH", _TOOL),
    ("pwsh not installed", _TOOL),
    ("pwsh is required", _TOOL),
    ("needs pwsh", _TOOL),
    ("requires pwsh", _TOOL),
    ("PowerShell 7 is", _TOOL),
    ("(PowerShell 7) is required", _TOOL),
    ("no PowerShell on PATH", _TOOL),
    ("needs PowerShell 7", _TOOL),
    ("Windows PowerShell 7 tool", _TOOL),
    # The reason names Windows, but on Windows the skip happens only when pwsh is missing.
    ("(SetErrorMode / GetErrorMode) exists only on the Windows venue", _PWSH),
    ("fsmonitor daemon and the PowerShell helpers are exercised on the Windows venue only", _PWSH),
    ("named pipes and pwsh are Windows-only here", _PWSH),
    ("a read-only attribute blocks File.Delete only on Windows", _PWSH),
    ("the step's sort order is pinned on Windows", _PWSH),
    ("the venue stage chain stages Windows builds", _PWSH),
    ("Windows PowerShell 5.1 is not installed", _TOOL),
    ("Windows PowerShell 5.1 (powershell.exe) not installed", _TOOL),
    ("requires Windows PowerShell 5.1", _TOOL),
    ("needs Windows PowerShell 5.1", _TOOL),
    ("needs both powershell.exe 5.1 and pwsh 7", _TOOL),
    ("git is not installed", _TOOL),
    ("git is required", _TOOL),
    ("git unavailable", _TOOL),
    ("no system git", _TOOL),
    ("Git Bash is required", "Git for Windows with bin\\bash.exe beside it"),
    ("needs a sleep binary on PATH", "Git for Windows' usr\\bin on PATH (sleep.exe)"),
    ("needs Windows icacls", _TOOL),
    ("this git predates GIT_NO_LAZY_FETCH", "git 2.44 or newer"),
    ("git before 2.46 does not read", "git 2.46 or newer"),
    ("driver on this git, so 'absent' would prove nothing", "a git that starts a configured textconv driver"),
    ("does not resolve a REFS/ spelling", "a case-insensitive TEMP directory"),
    (".NET csc.exe for mock-exe", ".NET Framework 4 csc.exe under %WINDIR%"),
    ("needs a real MSVC CRT", "msvcp140.dll and vcruntime140_1.dll in System32"),
    ("cannot create a symlink or a junction here", _LINK),
    ("cannot create a symlink or junction on this host", _LINK),
    ("cannot create a file symlink here", _LINK),
    ("no symlink privilege on this host", _LINK),
    ("no symlink rights on this host", _LINK),
    ("this host cannot create a file symlink", _LINK),
    ("this host cannot create a symlink", _LINK),
    ("this host cannot create a directory symlink", _LINK),
    ("this host cannot create a raw symbolic link", _LINK),
    ("this host cannot make a file symlink", _LINK),
    ("file symlinks need", _LINK),
    ("this host allows neither a directory symlink nor a junction", _LINK),
    ("could not make a junction", _LINK),
    ("cannot create a junction here", _LINK),
    ("cannot create a directory junction", _LINK),
    ("cannot make a junction or symlink on this host", _LINK),
    ("junction creation unavailable", _LINK),
    ("spelling on this platform or the link could not be made", _LINK + ", and " + _SHORT),
    ("8.3 short names are not generated on this volume", _SHORT),
    ("8.3 names are disabled on this volume", _SHORT),
    ("the fixture volume has no 8.3 alias", _SHORT),
    ("no free drive letter", _DRIVE),
    ("no unused drive letter", _DRIVE),
    ("no unmapped drive letter", _DRIVE),
    ("every drive letter", _DRIVE),
    ("every probe drive letter is in use", _DRIVE),
    ("every candidate drive letter is mounted", _DRIVE),
    ("the administrative share", _SHARE),
    ("the loopback admin share is not reachable", _SHARE),
    ("no loopback admin share reaches", _SHARE),
    ("ACLs do not deny the metadata read", _ACL),
    ("no USERNAME to build a deny entry for", _ACL),
    ("cannot deny access to the marker", _ACL),
    ("the deny entry does not make the marker unreadable", _ACL),
    ("icacls could not deny file creation", _ACL),
    ("setCaseSensitiveInfo needs admin here", _CASE),
    ("cannot make a case-sensitive directory", _CASE),
    ("this host cannot create a long path", _PATHS),
    ("is not on a drive letter", _PATHS),
    ("no folder is shallow enough", _PATHS),
    ("no writable directory without a .claude-state segment", _PATHS),
    ("TEMP sits under a .claude-state directory", _PATHS),
    ("a real merge-enqueue/refresh-hook-receipt process is alive", "no board merge process on the machine while the job runs"),
    ("could not remove git from PATH in this environment", "a PATH from which the git directories can be taken out"),
)


def machine_skip_need(reason: str) -> str | None:
    """What the machine lacks when ``reason`` is a listed machine-dependent skip, else ``None``."""
    return next((need for text, need in MACHINE_SKIPS if text in reason), None)


def refusal(reason: str, environ: Mapping[str, str] | None = None, platform: str | None = None) -> str | None:
    """The failure text for a machine-dependent skip in a GitHub Actions job on Windows, else ``None``."""
    env = os.environ if environ is None else environ
    if env.get("GITHUB_ACTIONS") != "true" or (sys.platform if platform is None else platform) != "win32":
        return None
    need = machine_skip_need(reason)
    if need is None:
        return None
    return (
        f"{MARKER}: this runner would skip the test: {reason} -- the runner needs {need}. A hosted Windows runner "
        "runs this test, so a skip here would hide it from a required check. Fix the runner "
        "(tools/repo_hygiene/hosted_windows_skips.py)."
    )


RUN_MARKER = "CI_PYTEST_RUN_REFUSED"
# r5: what a runner machine can hand down to narrow or empty a pytest run.
HANDED_DOWN_PYTEST = ("PYTEST_ADDOPTS", "PYTEST_PLUGINS")
# (pytest option attribute, flag): with each of these pytest can end with code 0 without running a test.
NO_TEST_OPTIONS = (
    ("collectonly", "--collect-only"),
    ("setuponly", "--setup-only"),
    ("setupplan", "--setup-plan"),
    ("showfixtures", "--fixtures"),
    ("show_fixtures_per_test", "--fixtures-per-test"),
)


def run_refusal(option: object, environ: Mapping[str, str] | None = None) -> str | None:
    """Why a pytest run in a GitHub Actions job cannot count as the job's tests, else ``None``.

    ``option`` is pytest's ``config.option``. Variable names only, never values: the log is public.
    """
    env = os.environ if environ is None else environ
    if env.get("GITHUB_ACTIONS") != "true":
        return None
    why = [f"{name} has a value" for name in HANDED_DOWN_PYTEST if env.get(name)]
    why += [f"{flag} runs no test" for attribute, flag in NO_TEST_OPTIONS if getattr(option, attribute, False)]
    if not why:
        return None
    return (
        f"{RUN_MARKER}: {'; '.join(why)}. A CI job runs every test its command names; clear the setting on the "
        "runner (tools/repo_hygiene/hosted_windows_skips.py)."
    )


def fail_machine_skip(report):
    """Turn a pytest test or collection report of a listed skip into a failure; every other report passes through unchanged."""
    if report.outcome != "skipped" or hasattr(report, "wasxfail"):
        return report
    where = report.longrepr
    reason = str(where[2]) if isinstance(where, tuple) and len(where) == 3 else str(where)
    refused = refusal(reason.removeprefix("Skipped: "))
    if refused is not None:
        report.outcome = "failed"
        report.longrepr = refused
    return report
