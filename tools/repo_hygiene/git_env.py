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

A checkout owned by another account is git's "dubious ownership" refusal (exit 128). ``run_git`` turns it into ``GitOwnershipRefusal``,
whose message starts with ``git-ownership-refused:`` and names ``git config --global safe.directory "<path>"`` as the remedy. Nothing from
the inherited ``GIT_CONFIG_*`` variables is carried to make that refusal go away (r1 did, and four adversary passes found four disagreements
with git's own parsing of them; the hub's STOP RULE removed the carry-over).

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


OWNERSHIP_TOKEN = "git-ownership-refused"
_OWNERSHIP_LINE = re.compile(r"^fatal: detected dubious ownership in repository at '.+'\r?$", re.MULTILINE)


class GitOwnershipRefusal(OSError):
    """git refused ``repo_root`` as "dubious ownership": the checkout belongs to another account (a sandbox user, an administrator).

    An ``OSError`` so every caller that already turns a git that cannot run into its own refusal (and the CLI's ``except OSError``) reports
    it with this text; the message starts with the stable token the PowerShell wrapper keys on and names the remedy.
    """


def _stderr_text(done: subprocess.CompletedProcess) -> str:
    stderr = done.stderr
    return stderr.decode("utf-8", "replace") if isinstance(stderr, (bytes, bytearray)) else (stderr or "")


def _ownership_refusal(repo_root: Path, done: subprocess.CompletedProcess) -> GitOwnershipRefusal | None:
    """The typed refusal when ``done`` is git's ownership failure, else ``None``.

    git's message is one whole line, ``fatal: detected dubious ownership in repository at '<path>'``. Only that line, with exit 128, is the
    refusal (adversary 374c6f04-A1): the words alone are not, because a configuration error can quote them
    (``fatal: bad boolean config value 'dubious ownership' for 'core.bare'``) and that failure keeps its own diagnostic and return code.
    A localized git prints another sentence and so stays a plain failure, which is the safe direction (the caller still refuses).
    """
    if done.returncode != 128 or _OWNERSHIP_LINE.search(_stderr_text(done)) is None:
        return None
    path = repo_root.as_posix()
    return GitOwnershipRefusal(
        f'{OWNERSHIP_TOKEN}: git will not read {path} because it is owned by another account ("dubious ownership"); nothing was admitted. '
        f'Remedy: run `git config --global safe.directory "{path}"` as the account that runs this tool, then retry.'
    )


def run_git(repo_root: Path, *args: str, check: bool = False, text: bool = False) -> subprocess.CompletedProcess:
    """``git -C <repo_root> <args...>`` with stdout and stderr captured and no inherited ``GIT_*`` variable.

    r2 STOP RULE: NO git config reaches the child (r1 carried inherited ``safe.directory`` entries across the strip and four adversary passes
    found four ways for that parsing to disagree with git). A checkout owned by another account makes git exit 128 with "dubious
    ownership"; that raises ``GitOwnershipRefusal`` naming ``git config --global safe.directory <path>``. Every other failure keeps its
    return code (or, with ``check=True``, raises ``CalledProcessError``).
    """
    done = subprocess.run(
        ["git", "-C", str(repo_root), *args],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=text,
        env=clean_git_environment(),
        creationflags=no_window_flags(),
    )
    refusal = _ownership_refusal(repo_root, done)
    if refusal is not None:
        raise refusal
    if check:
        done.check_returncode()
    return done
