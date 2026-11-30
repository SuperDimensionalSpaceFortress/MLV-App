"""The ONE way the payload extractor and its library start a git child (PINNED-EXTRACTOR-INVOCATION-CONTRACT-1, 71de8ab6-A4).

Why: git decides WHICH repository it answers about from the environment before it looks at ``-C``: ``GIT_INDEX_FILE`` swaps the index,
``GIT_DIR`` / ``GIT_WORK_TREE`` / ``GIT_COMMON_DIR`` swap the repository, ``GIT_OBJECT_DIRECTORY`` /
``GIT_ALTERNATE_OBJECT_DIRECTORIES`` swap the object store, and ``GIT_TRACE*`` append to a named file. The PowerShell wrapper
(``Invoke-PinnedPayloadInstall`` in tools/release-runtime-admission.psm1) removed every ``GIT_*`` variable before it started the CLI,
but a CLI run directly, with such a variable inherited, asked about another checkout's index and admitted an archive its own
``--repo-root`` did not track.

What: ``clean_git_environment`` returns the environment with every ``GIT_*`` variable removed (any letter case, since Windows variable
names are case-insensitive), and ``run_git`` starts ``git -C <repo_root> ...`` with exactly that environment. The wrapper strips by the
same prefix (``GIT_ENV_PREFIX``); ``test_extractor_invocation_contract.py`` pins both ends, so they cannot drift.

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


_MAX_COUNT_DIGITS = 18
_KEY_NAME = re.compile(r"^GIT_CONFIG_KEY_([0-9]{1,%d})$" % _MAX_COUNT_DIGITS)


def safe_directory_config_args(env: Mapping[str, str] | None = None) -> list[str]:
    """``-c safe.directory=<value>`` for each inherited ``GIT_CONFIG_COUNT`` / ``GIT_CONFIG_KEY_n`` / ``GIT_CONFIG_VALUE_n`` entry that sets
    ``safe.directory`` (adversary 4703cce6-A1), and nothing else.

    Why: a checkout owned by another account (a sandbox user) is "dubious ownership" to git (exit 128) unless ``safe.directory`` names it,
    and an environment may carry that through these variables. Dropping them made an honest tracked archive read as untracked. Every other
    inherited config key (``core.worktree``, ``include.path``, ``core.fsmonitor``, ...) could re-aim or run something, so it stays out;
    ``GIT_CONFIG_GLOBAL`` / ``GIT_CONFIG_SYSTEM`` / ``GIT_CONFIG_PARAMETERS`` are dropped with the rest of ``GIT_*``.
    """
    source = {name.upper(): value for name, value in (os.environ if env is None else env).items()}
    count = source.get("GIT_CONFIG_COUNT", "")
    if not count.isascii() or not count.isdigit():
        return []
    # The count may be any size or spelling (adversary 7a2ddc0d-A2: 5000 leading zeros made int() raise). Past 18 significant digits it is
    # "larger than any index"; below that it is exact. Entries are read from the keys that EXIST, never from range(count) (A1).
    significant = count.lstrip("0") or "0"
    limit = int(significant) if len(significant) <= _MAX_COUNT_DIGITS else 10 ** _MAX_COUNT_DIGITS
    indexes = sorted({int(match.group(1)) for name in source if (match := _KEY_NAME.match(name))})
    args: list[str] = []
    for index in indexes:
        key = source.get(f"GIT_CONFIG_KEY_{index}")
        value = source.get(f"GIT_CONFIG_VALUE_{index}")
        if index < limit and key is not None and value is not None and key.strip().lower() == "safe.directory":
            args += ["-c", f"safe.directory={value}"]
    return args


def run_git(repo_root: Path, *args: str, check: bool = False, text: bool = False) -> subprocess.CompletedProcess:
    """``git -C <repo_root> <args...>`` with stdout and stderr captured, no inherited ``GIT_*`` variable, and only ``safe.directory`` config."""
    return subprocess.run(
        ["git", *safe_directory_config_args(), "-C", str(repo_root), *args],
        check=check,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=text,
        env=clean_git_environment(),
        creationflags=no_window_flags(),
    )
