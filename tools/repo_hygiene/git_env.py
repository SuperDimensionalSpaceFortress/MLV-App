"""The ONE way the payload extractor and its library start a git child (PINNED-EXTRACTOR-INVOCATION-CONTRACT-1, 71de8ab6-A4).

Why: git decides WHICH repository it answers about from the environment before it looks at ``-C``: ``GIT_INDEX_FILE`` swaps the index,
``GIT_DIR`` / ``GIT_WORK_TREE`` / ``GIT_COMMON_DIR`` swap the repository, ``GIT_OBJECT_DIRECTORY`` /
``GIT_ALTERNATE_OBJECT_DIRECTORIES`` swap the object store, and ``GIT_TRACE*`` append to a named file. The PowerShell wrapper
(``Invoke-PinnedPayloadInstall`` in tools/release-runtime-admission.psm1) removed every ``GIT_*`` variable before it started the CLI,
but a CLI run directly, with such a variable inherited, asked about another checkout's index and admitted an archive its own
``--repo-root`` did not track.

What: ``clean_git_environment`` returns the environment with every ``GIT_*`` variable removed (any letter case, since Windows variable
names are case-insensitive), and ``run_git`` starts ``git -C <repo_root> ...`` with that environment plus the inherited ``safe.directory``
config entries (``git_config_environment``: an ownership exception is not a repository choice). The wrapper strips by the same prefix
(``GIT_ENV_PREFIX``) and carries the same entries by the same rule; ``test_extractor_invocation_contract.py`` pins both ends, so they
cannot drift.

What it does NOT do: choose the repository (``-C`` still does), change stdout/stderr capture, or hide anything git needs to run
(``PATH``, ``HOME``, ``SystemRoot`` and the rest stay).
"""

from __future__ import annotations

import os
import re
import subprocess
from pathlib import Path
from typing import Mapping

from .hidden_spawn import no_window_flags

GIT_ENV_PREFIX = "GIT_"


def clean_git_environment(env: Mapping[str, str] | None = None) -> dict[str, str]:
    """A copy of ``env`` (default: this process's environment) without any ``GIT_*`` variable; the argument is never mutated."""
    source = os.environ if env is None else env
    return {name: value for name, value in source.items() if not name.upper().startswith(GIT_ENV_PREFIX)}


_INT_MAX = 2**31 - 1
# git reads GIT_CONFIG_COUNT with strtoul(base 10): leading C whitespace, an optional sign, decimal digits, and the WHOLE string must be
# consumed (``1 `` is "bogus count"); the empty string is a count of 0. A negative number wraps to a huge unsigned value, and anything over
# INT_MAX is "too many entries". Both end git with exit 128. (Probed against git 2.56, see the r2 run dir's git-count-probe.txt.)
_COUNT_TEXT = re.compile(r"[ \t\n\v\f\r]*([+-]?)([0-9]+)", re.ASCII)
_INDEXED = re.compile(r"^GIT_CONFIG_(KEY|VALUE)_(0|[1-9][0-9]{0,17})$")


def parse_git_config_count(text: str) -> int | None:
    """The number git reads from ``GIT_CONFIG_COUNT=<text>``, or ``None`` when git refuses it (a fatal config error). Never raises."""
    if text == "":
        return 0
    match = _COUNT_TEXT.fullmatch(text)
    if match is None:
        return None
    sign, digits = match.groups()
    significant = digits.lstrip("0")
    if not significant:
        return 0
    if sign == "-" or len(significant) > 10:  # -n wraps to more than INT_MAX; the length test keeps int() away from a 5000-digit string
        return None
    value = int(significant)
    return value if value <= _INT_MAX else None


def git_config_environment(env: Mapping[str, str] | None = None) -> dict[str, str]:
    """The ``GIT_CONFIG_COUNT`` / ``GIT_CONFIG_KEY_n`` / ``GIT_CONFIG_VALUE_n`` set a git child receives: the inherited ``safe.directory``
    entries, renumbered from 0, and nothing else (adversary 4703cce6-A1, ae420fb4-A1/A2).

    Why: a checkout owned by another account (a sandbox user) is "dubious ownership" to git (exit 128) unless ``safe.directory`` names it,
    and an environment may carry that through these variables. Every other inherited config key (``core.worktree``, ``include.path``,
    ``core.fsmonitor``, ...) could re-aim or run something, so it stays out; ``GIT_CONFIG_GLOBAL`` / ``GIT_CONFIG_SYSTEM`` /
    ``GIT_CONFIG_PARAMETERS`` are dropped with the rest of ``GIT_*``. The entries travel in the ENVIRONMENT, never as ``-c`` arguments, so no
    command-line length depends on how many there are (ae420fb4-A1: 1600 entries made a 42297-character command line, WinError 206).

    One rule, git's own (ae420fb4-A2; the PowerShell wrapper has the same one): when git would accept the whole inherited set (the count
    parses as above and every key and value below it exists) the safe.directory entries are carried; when git would refuse it, the count is
    handed on UNCHANGED and alone, so the child's git dies exactly as it would have, and nothing is admitted that git would not admit.
    """
    # Plain ASCII names only: str.upper() folds a dotless i into I, and such a look-alike is not a variable git reads.
    source = {name.upper(): value for name, value in (os.environ if env is None else env).items() if name.isascii()}
    raw = source.get("GIT_CONFIG_COUNT")
    if raw is None:
        return {}
    count = parse_git_config_count(raw)
    if count is None:
        return {"GIT_CONFIG_COUNT": raw}
    if count == 0:
        return {}
    keys: dict[int, str] = {}
    values: dict[int, str] = {}
    for name, value in source.items():
        match = _INDEXED.match(name)
        if match is not None:
            (keys if match.group(1) == "KEY" else values)[int(match.group(2))] = value
    # git reads every index below the count and dies on a missing key or value; count the ones present before touching range(count).
    if sum(1 for index in keys if index < count) != count or sum(1 for index in values if index < count) != count:
        return {"GIT_CONFIG_COUNT": raw}
    carried = [values[index] for index in range(count) if keys[index].isascii() and keys[index].lower() == "safe.directory"]
    if not carried:
        return {}
    child = {"GIT_CONFIG_COUNT": str(len(carried))}
    for slot, value in enumerate(carried):
        child[f"GIT_CONFIG_KEY_{slot}"] = "safe.directory"
        child[f"GIT_CONFIG_VALUE_{slot}"] = value
    return child


def run_git(repo_root: Path, *args: str, check: bool = False, text: bool = False) -> subprocess.CompletedProcess:
    """``git -C <repo_root> <args...>`` with stdout and stderr captured, no inherited ``GIT_*`` variable, and only ``safe.directory`` config
    (carried in the child's environment, see ``git_config_environment``)."""
    child_env = clean_git_environment()
    child_env.update(git_config_environment())
    return subprocess.run(
        ["git", "-C", str(repo_root), *args],
        check=check,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=text,
        env=child_env,
        creationflags=no_window_flags(),
    )
