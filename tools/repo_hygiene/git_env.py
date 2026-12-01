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
whose message starts with ``git-ownership-refused:`` and names ``git config --global --add safe.directory "<path>"`` as the remedy (``--add``: without it git replaces the one existing value
and exits 5 when the account has several, adversary 97cd08b9-A1). Nothing from
the inherited ``GIT_CONFIG_*`` variables is carried to make that refusal go away (r1 did, and four adversary passes found four disagreements
with git's own parsing of them; the hub's STOP RULE removed the carry-over).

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


OWNERSHIP_TOKEN = "git-ownership-refused"
# The extractor CLI returns this exit code, and only this, when ``GitOwnershipRefusal`` ended its run (any exception chain that holds one);
# the PowerShell wrapper (``$ownershipExitCode`` in tools/release-runtime-admission.psm1) keys its ``refusal`` token on it. A test pins the
# two numbers together. It is a code, not text, because text in the extractor's stderr can carry a string an attacker influences (a manifest
# path that quotes the token, adversary a9b9404e-A2).
OWNERSHIP_EXIT_CODE = 75


class GitOwnershipRefusal(OSError):
    """git's probes indicate that ``repo_root`` was refused as "dubious ownership": the checkout may belong to another account (a sandbox user,
    an administrator). The text is a conditional, not a claim: see ``_ownership_refusal``.

    An ``OSError`` so every caller that already turns a git that cannot run into its own refusal (and the CLI's ``except OSError``) reports
    it with this text; the message starts with the stable token and names the remedy. The CLI turns it into ``OWNERSHIP_EXIT_CODE``.
    """


def ownership_refusal_in(exc: BaseException | None) -> bool:
    """True when ``exc`` or anything on its ``__cause__`` / ``__context__`` chain is a ``GitOwnershipRefusal`` (the library wraps it in
    ``PayloadIntegrityError(...) from exc``). The test is by TYPE; the message text is never read."""
    seen: set[int] = set()
    pending = [exc]
    while pending:
        current = pending.pop()
        if current is None or id(current) in seen:
            continue
        seen.add(id(current))
        if isinstance(current, GitOwnershipRefusal):
            return True
        pending.extend((current.__cause__, current.__context__))
    return False


def _start_git(argv_tail: list[str], *, text: bool) -> subprocess.CompletedProcess:
    """The ONE place a git child is spawned: no inherited ``GIT_*`` variable, output captured, no console window."""
    return subprocess.run(
        ["git", *argv_tail],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=text,
        env=clean_git_environment(),
        creationflags=no_window_flags(),
    )


def _stat_row(path: Path) -> tuple:
    """``(inode, size, mtime_ns)`` of ``path``, ``None`` when it is absent, ``("unreadable",)`` when it cannot be examined at all."""
    try:
        info = os.stat(path)
    except FileNotFoundError:
        return (None,)
    except OSError:
        return ("unreadable",)
    return (info.st_ino, info.st_size, info.st_mtime_ns)


def _config_witness(repo_root: Path) -> tuple:
    """A fingerprint of the repository config files git reads for this checkout, from ``stat`` alone (no git, no parsing of anything git
    printed), so two readings can be compared without trusting that the repository held still between them.

    r4 (427911b3-A1 / 6b1950a7-A1): a classification built from observations at different moments is only as good as the claim that nothing
    moved in between, and no count of probes can show that (a writer that repairs a config value before one probe and restores it before the
    next defeats any finite count). So the ownership claim also needs this witness to be identical before the first probe and after the last:
    a config file rewritten or replaced in between, restored or not, is "the state moved" and the failure keeps its return code.
    Files: in the git directory ``config``, ``config.worktree`` and ``commondir``; for a linked worktree (``.git`` is a file naming the git
    directory) that pointer file and the same three in that directory and in its common directory; for a bare repository the same three in
    the root. A file that cannot be examined at all reads the same way twice, so it never changes a claim by itself."""
    dot_git = repo_root / ".git"
    git_dirs: list[Path] = []
    try:
        if dot_git.is_dir():
            git_dirs.append(dot_git)
        elif dot_git.is_file():
            first = dot_git.read_text(encoding="utf-8", errors="replace").strip().splitlines()[:1]
            if first and first[0].startswith("gitdir:"):
                target = Path(first[0][len("gitdir:"):].strip())
                target = target if target.is_absolute() else repo_root / target
                git_dirs.append(target)
                common_file = target / "commondir"
                if common_file.is_file():
                    named = common_file.read_text(encoding="utf-8", errors="replace").strip().splitlines()[:1]
                    if named:
                        common = Path(named[0].strip())
                        git_dirs.append(common if common.is_absolute() else target / common)
        else:
            git_dirs.append(repo_root)
    except OSError:
        git_dirs.append(repo_root)
    rows: list[tuple] = []
    if dot_git.is_file():  # a linked worktree's pointer file; a .git DIRECTORY's own mtime moves with any unrelated lock file, so it is not read
        rows.append((str(dot_git), _stat_row(dot_git)))
    for git_dir in git_dirs:
        for name in ("config", "config.worktree", "commondir"):
            rows.append((str(git_dir / name), _stat_row(git_dir / name)))
    return tuple(rows)


# Characters that no common shell (cmd, PowerShell, POSIX sh) reads specially inside double quotes. Anything else (``$``, a backtick, ``%``, ``!``,
# a quote, ``&``, ``(``...) can make a pasted command append a different path than the one refused (adversary 74003aa4-A1).
_QUOTE_SAFE_PUNCTUATION = frozenset(" ./:+=,@-_")


def _safe_directory_value_is_literal(value: str) -> bool:
    """True only when git reads ``value`` as exactly one checkout: an absolute path with no ``*`` in it.

    r6 (adversary sol-r5 blocker): git does not read every ``safe.directory`` value literally. ``*`` trusts every repository, and a value that ends
    in ``/*`` trusts every repository beneath that directory (git 2.46+), so a checkout literally named ``/srv/checkouts/*`` turned the probe pair
    AND the recommended remedy into a grant for all of ``/srv/checkouts``. Git also expands a leading ``~`` and ``%(prefix)/`` and ignores a relative
    value. Any ``*`` is refused, not only the trailing one, because the point is that this code does not guess what git's matcher does with it.
    The test ``test_a_safe_directory_value_the_helper_calls_literal_never_trusts_more_than_that_checkout_in_real_git`` asks real git."""
    if not value or "*" in value or value.startswith(("~", "%(")):
        return False
    return value.startswith("/") or (len(value) >= 3 and value[0].isalpha() and value[1] == ":" and value[2] in "/\\")


def _remedy_text(path: str) -> str:
    """The remedy sentence: a pasteable command only when ``path`` survives double quotes in every common shell, else the exact path on its own
    with the instruction to quote it for the reader's shell (this text does not guess which shell that is)."""
    if path and all(char.isalnum() or char in _QUOTE_SAFE_PUNCTUATION for char in path):
        return f'Remedy: run `git config --global --add safe.directory "{path}"` as the account that runs this tool, then retry; '
    return (
        f"Remedy: as the account that runs this tool, append this exact path with `git config --global --add safe.directory <path>` (quote it for "
        f"your shell; the path holds a character a shell reads specially, so it is not put in a command here): {path} then retry; "
    )


def _ownership_refusal(repo_root: Path) -> GitOwnershipRefusal | None:
    """The typed refusal when git ITSELF says ownership is the only thing standing between it and ``repo_root``, else ``None``.

    Behaviour, not words (adversary a9b9404e-A1: r2 matched git's message line and a config value holding a newline put that line into git's
    own ``bad boolean config value`` message). Fixed, inert probes, ``git -C <root> rev-parse --git-dir``, and no output is read:
    1. WITHOUT any config: if git can read the checkout, ownership is not the problem, so the failure keeps its return code.
    2. With ``-c safe.directory=<this exact checkout>`` (one command-line pair we write ourselves, never inherited config, never ``*``): if git
       can read it now, the one thing that changed was git's ownership rule, so git itself says this is a foreign-owned checkout.
    3. The plain probe again, so a checkout that changed state between 1 and 2 is not mistaken for a foreign-owned one.
    The result is only a classification and is never used to admit anything. The probe is the fixed ``rev-parse --git-dir`` and not the caller's
    own command, because the checkout is another account's: re-running arbitrary arguments there (``hash-object`` runs clean filters, ``status``
    runs ``core.fsmonitor``) would execute that account's repository configuration, which is exactly what git's refusal protects against;
    ``core.fsmonitor=false`` is passed as well. A git that cannot make the second probe succeed (an old git, a path it spells differently)
    leaves the failure plain, which is the safe direction: the caller still refuses.
    """
    plain = ["-C", str(repo_root), "rev-parse", "--git-dir"]
    witness = _config_witness(repo_root)
    if _start_git(plain, text=False).returncode == 0:
        return None
    path = repo_root.resolve().as_posix()  # git compares the real path of the checkout
    if not _safe_directory_value_is_literal(path):
        return None  # no pair and no remedy that git could read as more than this checkout (see ``_safe_directory_value_is_literal``)
    lifted =["-C", str(repo_root), "-c", f"safe.directory={path}", "-c", "core.fsmonitor=false", "rev-parse", "--git-dir"]
    if _start_git(lifted, text=False).returncode != 0:
        return None
    # Pass 7 (8de77872-A1): a checkout whose state changed between the probes (a bad config value in this account's own checkout repaired by
    # another process) reads 128 / 128 / 0 as well. The plain probe runs once more: the claim stands only when the checkout was unreadable
    # WITHOUT the pair on both sides of the lifted probe.
    if _start_git(plain, text=False).returncode == 0:
        return None
    # r4 (6b1950a7-A1): and the config files git read must be the same files they were before the first probe, so a writer that repaired a
    # value for the lifted probe and put it back for this one is not mistaken for a foreign owner (see ``_config_witness``).
    if _config_witness(repo_root) != witness:
        return None
    return GitOwnershipRefusal(
        # r5 (hub ruling on a8a89550-A1 / A2): a CONDITIONAL, not a claim. The probes ran at different moments, and no finite probe set or stat
        # witness shows that a config the checkout's own writer can change held still between them, so the text says what the probes
        # indicate and what it means when the remedy does not help. The token, the exit code and the type are unchanged (callers key on them).
        f'{OWNERSHIP_TOKEN}: git\'s probes indicate an ownership refusal for {path} ("dubious ownership"); nothing was admitted. '
        f'{_remedy_text(path)}'
        f'if adding safe.directory does not help, the cause is something else (for example a config that changed during the probes); '
        f'the failure still refuses and nothing is admitted.'
    )


def run_git(repo_root: Path, *args: str, check: bool = False, text: bool = False) -> subprocess.CompletedProcess:
    """``git -C <repo_root> <args...>`` with stdout and stderr captured and no inherited ``GIT_*`` variable.

    r2 STOP RULE: NO git config reaches the child (r1 carried inherited ``safe.directory`` entries across the strip and four adversary passes
    found four ways for that parsing to disagree with git). A command that exits 128 is probed once (``_ownership_refusal``): when git itself
    lifts the failure with ``safe.directory=<this checkout>`` it raises ``GitOwnershipRefusal`` naming ``git config --global --add safe.directory
    <path>``. Every other failure keeps its return code (or, with ``check=True``, raises ``CalledProcessError``).
    """
    done = _start_git(["-C", str(repo_root), *args], text=text)
    if done.returncode == 128:
        refusal = _ownership_refusal(repo_root)
        if refusal is not None:
            raise refusal
    if check:
        done.check_returncode()
    return done
