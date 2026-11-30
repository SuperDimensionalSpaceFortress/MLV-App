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
import subprocess
from pathlib import Path
from typing import Mapping

from .hidden_spawn import no_window_flags

GIT_ENV_PREFIX = "GIT_"


def clean_git_environment(env: Mapping[str, str] | None = None) -> dict[str, str]:
    """A copy of ``env`` (default: this process's environment) without any ``GIT_*`` variable; the argument is never mutated."""
    source = os.environ if env is None else env
    return {name: value for name, value in source.items() if not name.upper().startswith(GIT_ENV_PREFIX)}


def run_git(repo_root: Path, *args: str, check: bool = False, text: bool = False) -> subprocess.CompletedProcess:
    """``git -C <repo_root> <args...>`` with stdout and stderr captured and no inherited ``GIT_*`` variable."""
    return subprocess.run(
        ["git", "-C", str(repo_root), *args],
        check=check,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=text,
        env=clean_git_environment(),
        creationflags=no_window_flags(),
    )
