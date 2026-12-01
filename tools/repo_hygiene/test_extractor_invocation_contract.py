"""PINNED-EXTRACTOR-INVOCATION-CONTRACT-1: the extractor CLI and its PowerShell wrapper agree on how git is started and on what an
old extractor is refused with.

Two findings from PR 862 r11 (Grok G12, PR comment 7066269759) are pinned here:

* 71de8ab6-A4 (tools/repo_hygiene/extract_vendored_native_payload.py:51, introduced major). Run directly, the CLI's record-only
  admission asked ``git ls-files`` about whatever index an inherited ``GIT_INDEX_FILE`` (or ``GIT_DIR``) named, so a checkout that did
  NOT track the archive was admitted on the strength of another checkout's index. The PowerShell wrapper already removed every
  ``GIT_*`` variable; the CLI now does the same for every git child through ONE helper (``tools.repo_hygiene.git_env``).
* e9d903be-A3 (tools/release-runtime-admission.psm1:503, introduced). A ``-RepoRoot`` checkout whose extractor predates
  ``--transaction-id`` / ``--record-only`` made argparse exit 2 and the caller report a bare exit 28. The wrapper now refuses with the
  stable token ``extractor-contract-unsupported``, naming the cause and the extractor path. The refusal stays fail-closed.
"""

from __future__ import annotations

import ast
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
EXTRACTOR = ROOT / "tools" / "repo_hygiene" / "extract_vendored_native_payload.py"
PAYLOADS = ROOT / "tools" / "repo_hygiene" / "vendored_native_payloads.py"
MODULE = ROOT / "tools" / "release-runtime-admission.psm1"
MANIFEST_REL = Path("tools") / "gates" / "vendored-native-payloads.json"
ARCHIVE_REL = Path("platform") / "qt" / "FFmpeg" / "ffmpegWin64.zip"
PAYLOAD_ID = "ffmpeg-windows-x86_64"
PWSH = shutil.which("pwsh")
TOKEN = "extractor-contract-unsupported"


def _git(cwd: Path, *args: str, env: dict | None = None) -> subprocess.CompletedProcess:
    base = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
    base.update(env or {})
    return subprocess.run(["git", "-C", str(cwd), *args], capture_output=True, text=True, env=base, timeout=300)


def _run_cli(repo: Path, out_dir: Path, env_extra: dict) -> subprocess.CompletedProcess:
    """The CLI exactly as a direct caller runs it: record-only, from this checkout's package, against ``repo``."""
    env = dict(os.environ)
    for name in [n for n in env if n.upper().startswith("GIT_")]:
        del env[name]
    env.update(env_extra)
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    return subprocess.run(
        [sys.executable, "-S", "-m", "tools.repo_hygiene.extract_vendored_native_payload",
         "--repo-root", str(repo), "--payload-id", PAYLOAD_ID, "--archive-reference", "ffmpegWin64.zip",
         "--output-dir", str(out_dir), "--record-only", "--verify-installed"],
        cwd=str(ROOT), capture_output=True, text=True, env=env, timeout=600,
    )


TABLE_OWNERS = frozenset({"sys"})  # the module whose ``modules`` table hands out any module by a computed name
SPAWN_APIS = frozenset({"run", "Popen", "call", "check_call", "check_output", "getoutput", "getstatusoutput"})


def _spawn_lines(source: str) -> list[int]:
    """Line numbers of every call to a subprocess spawn API, reached as ``subprocess.fn``, through a module alias, or by from-import."""
    tree = ast.parse(source)
    modules: set[str] = set()
    table_owners: set[str] = set()  # the names `import sys [as x]` binds
    functions: set[str] = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            modules.update((alias.asname or alias.name) for alias in node.names if alias.name == "subprocess")
            table_owners.update((alias.asname or alias.name) for alias in node.names if alias.name in TABLE_OWNERS)
        elif isinstance(node, ast.ImportFrom) and node.module == "subprocess":
            functions.update((alias.asname or alias.name) for alias in node.names if alias.name in SPAWN_APIS)
    lines = []
    attribute_bases = {id(node.value) for node in ast.walk(tree) if isinstance(node, ast.Attribute)}
    for node in ast.walk(tree):
        # a9b9404e-A3 / 8de77872-A2: the builtin importer hands out any module under a name the scan never saw, whatever its argument looks like
        # (`'sub' + 'process'`, a variable) and however it is reached (`loader = __import__`, `[__import__][0]`); the NAME is the offender.
        # 427911b3-A2: the same importer reached as an attribute of any object (`builtins.__import__`, `sys.modules['builtins'].__import__`) or
        # from-imported under another name (`from builtins import __import__ as load`) is named by an Attribute / alias, not by a Name.
        if (isinstance(node, ast.Name) and node.id == "__import__") or (isinstance(node, ast.Attribute) and node.attr == "__import__") or (
                isinstance(node, ast.ImportFrom) and any(a.name == "__import__" for a in node.names)):
            lines.append(node.lineno)
        # 6b1950a7-A2: another module's copy of the module (`from tools.repo_hygiene.git_env import subprocess as sp`, `git_env.subprocess.run`) is
        # the module reached by a name this scan does not follow; it is imported only as `import subprocess`, so any other route to it is the offender.
        if (isinstance(node, ast.Attribute) and node.attr == "subprocess") or (
                isinstance(node, ast.ImportFrom) and node.module != "subprocess" and any(a.name == "subprocess" for a in node.names)):
            lines.append(node.lineno)
        # a8a89550-A3: the module looked up by its NAME as a string argument or subscript (`sys.modules['subprocess']`, `sys.modules.get(...)`,
        # `getattr(x, 'subprocess')`) is reached without the import this scan follows.
        if (isinstance(node, ast.Subscript) and isinstance(node.slice, ast.Constant) and node.slice.value == "subprocess") or (
                isinstance(node, ast.Call) and any(isinstance(a, ast.Constant) and a.value == "subprocess" for a in node.args)):
            lines.append(node.lineno)
        # 374c6f04-A2: a dynamic importer hands the module out under a name the import scan never saw, so importing the importer is the offender.
        if (isinstance(node, ast.Import) and any(a.name.split(".")[0] == "importlib" for a in node.names)) or (
                isinstance(node, ast.ImportFrom) and (node.module or "").split(".")[0] == "importlib"):
            lines.append(node.lineno)
        # r2, adversary ae420fb4-A3 (the class, not the spelling): the module may only be used as `<module>.<attribute>`. Any other use of its
        # name (`sp = subprocess`, `a = b = subprocess`, `(sp := subprocess)`, `go(subprocess)`, `[subprocess][0]`) hands the module on under
        # a name this guard does not follow, so the bare use is the offender.
        if isinstance(node, ast.Name) and isinstance(node.ctx, ast.Load) and node.id in modules and id(node) not in attribute_bases:
            lines.append(node.lineno)
        # adversary 7a2ddc0d-A4: a spawn API is an offender wherever it is NAMED, not only where it is called, so `spawn = subprocess.run`,
        # `getattr(subprocess, "run")` and `from subprocess import *` cannot hide the call from the guard.
        # 4636af7f-A4: and so is the module's namespace (`subprocess.__dict__['run']`, `.__getattribute__('run')`, `from subprocess import __dict__`).
        if isinstance(node, ast.Attribute) and isinstance(node.value, ast.Name) and node.value.id in modules and (
                node.attr in SPAWN_APIS or node.attr.startswith("__")):
            lines.append(node.lineno)
        elif isinstance(node, ast.ImportFrom) and node.module == "subprocess" and any(
                a.name == "*" or a.name in SPAWN_APIS or a.name.startswith("__") for a in node.names):
            lines.append(node.lineno)
        elif isinstance(node, ast.Call) and isinstance(node.func, ast.Name):
            if node.func.id in functions:
                lines.append(node.lineno)
            elif node.func.id in {"getattr", "eval", "exec", "vars"} and node.args:
                first = node.args[0]
                if (isinstance(first, ast.Name) and first.id in modules) or (isinstance(first, ast.Constant) and first.value == "subprocess"):
                    lines.append(node.lineno)
        # r6 (adversary sol-r5 hardening, line 90): a subscript or call that names the module as a STRING is only the spelled-out case. The
        # class is the interpreter's module TABLE, which hands out any module under a key this scan cannot compute (`sys.modules['sub' + 'process']`,
        # a name held in a variable, `table = sys.modules`, `from sys import modules`, `vars(sys)`, `sys.__dict__`). Naming the table is the offender,
        # as naming `__import__` is. This is a lint over two files that have no use for the table, not a proof about arbitrary code.
        # d3892cc2-A1: the owner of the table is held to the same rule as the subprocess module above: used only as `sys.<attribute>`, under any
        # import alias; a bare use (`vars(system)`, `s = sys`, `go(sys)`) hands it on under a name this scan does not follow.
        if (isinstance(node, ast.Attribute) and (node.attr == "modules" or (node.attr == "__dict__" and isinstance(node.value, ast.Name)
                                                                              and node.value.id in table_owners))) or (
                isinstance(node, ast.ImportFrom) and node.module in TABLE_OWNERS and any(a.name in {"modules", "__dict__", "*"} for a in node.names)) or (
                isinstance(node, ast.Name) and isinstance(node.ctx, ast.Load) and node.id in table_owners and id(node) not in attribute_bases):
            lines.append(node.lineno)
    return sorted(set(lines))


def _wrapper_strips_prefix(text: str, prefix: str) -> bool:
    """A LIVE (non-comment) line of the wrapper removes environment entries whose name is ``-like '<prefix>*'``."""
    text = re.sub(r"<#.*?#>", "", text, flags=re.S)  # adversary 7a2ddc0d-A5: a block comment is not a rule. (A dead branch or a here-string is
    # not seen by this textual guard; the behavioural wrapper tests below prove the LIVE strip, which is the real pin.)
    for line in text.splitlines():
        code = line.lstrip()
        if code.startswith("#"):
            continue
        if f"-like '{prefix}*'" in code and ".Remove(" in code:
            return True
    return False


# r2 STOP RULE (hub ruling HUB-TICK 20261130T1523Z): the safe.directory carry-over of r1 is GONE. Three adversary passes on r1 and a fourth on r2
# (4636af7f: A1 a wrapped negative count, A2 a final-LF variable name read through `$`, A3 case-folded duplicate names) each found a NEW way
# for a hand-written re-implementation of git's GIT_CONFIG_* parsing to disagree with git, so no GIT_* variable reaches a git child at all and
# the repository's owner decides: a checkout owned by another account is refused with a typed, named remedy instead of being carried through.
#
# What git prints for a checkout owned by another account (git 2.56, ``GIT_TEST_ASSUME_DIFFERENT_OWNER=1`` produces the same text), and what it
# prints for failures that are NOT an ownership refusal and must keep their plain return code.
OWNERSHIP_STDERR = (
    "fatal: detected dubious ownership in repository at 'C:/some/checkout'\nTo add an exception for this directory, call:\n\n"
    "\tgit config --global --add safe.directory C:/some/checkout\n",
    "fatal: detected dubious ownership in repository at '/srv/checkout'\n",
    "warning: LF will be replaced by CRLF\r\nfatal: detected dubious ownership in repository at 'C:/some/checkout'\r\nTo add an exception"
    " for this directory, call:\r\n",
)
# r3, a9b9404e-A1 / A2 (the class: a failure classified by TEXT that an attacker-influenced string can reach): r2 matched git's whole message line
# and an embedded newline in a config VALUE put that very line into git's own `bad boolean config value` message. The words git prints, in
# any spelling, decide nothing now; git's BEHAVIOUR does (OwnershipRefusalTests). These are the texts that used to be classified and must
# keep their plain return code whenever the repository is readable.
NOT_OWNERSHIP_STDERR = (
    "fatal: bad boolean config value 'not-a-bool\nfatal: detected dubious ownership in repository at 'C:/unrelated'\ntrailer' for 'core.bare'\n",
    "fatal: not a git repository (or any of the parent directories): .git\n",
    "fatal: pathspec 'x' did not match any files\n",
    "error: pathspec ':(literal)platform/qt/FFmpeg/ffmpegWin64.zip' did not match any file(s) known to git\n",
    "",
    "fatal: bad boolean config value 'dubious ownership' for 'core.bare'\n",
    "fatal: bad boolean config value 'detected dubious ownership in repository at 'x'' for 'core.bare'\n",
    "error: bad config line 1 in file .git/config (dubious ownership)\nfatal: unable to read config file '.git/config'\n",
    "FATAL: Detected Dubious Ownership in repository at '/srv/checkout'\n",
    "fatal: detected dubious ownership in repository\n",
    "hint: fatal: detected dubious ownership in repository at '/srv/checkout'\n",
)
# r5 (adversary 97cd08b9-A1): ``git config --global safe.directory <path>`` REPLACES the one existing value, and exits 5 when the account already
# has several (a multivalued key), so it is not a remedy for an account that trusts other checkouts; ``--add`` appends (git's own hint says so).
REMEDY = "git config --global --add safe.directory"
TOKEN_OWNERSHIP = "git-ownership-refused"


def _fake_git(returncode: int, stderr: str, *, as_bytes: bool):
    """A stand-in for ``subprocess.run`` that answers every git call with ``returncode`` and ``stderr`` (bytes like run_git's default capture,
    or text like ``text=True``), and records the argv and environment it was started with."""
    seen: dict = {}

    def fake_run(argv, **kwargs):
        seen["argv"], seen["env"] = list(argv), kwargs.get("env")
        out, err = (b"", stderr.encode("utf-8")) if as_bytes else ("", stderr)
        return subprocess.CompletedProcess(argv, returncode, out, err)

    return fake_run, seen


def _scripted_git(original: int, *, plain_probe: int, safe_probe: int, stderr: str = ""):
    """A stand-in for ``subprocess.run`` that answers by BEHAVIOUR, the way git does: the ownership probe WITHOUT ``safe.directory`` returns
    ``plain_probe``, the same probe WITH a ``safe.directory=`` pair returns ``safe_probe``, anything else is the original command and returns
    ``original`` with ``stderr``. ``calls`` records every argv."""
    calls: list[list[str]] = []
    # r3 pass 7 (A1): ``plain_probe`` may be a sequence, one answer per successive plain probe (the last one repeats), so a test can make the
    # checkout change state between the probes.
    plain_answers = list(plain_probe) if isinstance(plain_probe, (list, tuple)) else [plain_probe]

    def fake_run(argv, **kwargs):
        calls.append(list(argv))
        has_safe = any(str(a).startswith("safe.directory=") for a in argv)
        is_probe = list(argv[-2:]) == ["rev-parse", "--git-dir"]
        if is_probe and not has_safe:
            plain = plain_answers.pop(0) if len(plain_answers) > 1 else plain_answers[0]
        else:
            plain = plain_probe
        code = (safe_probe if has_safe else plain) if is_probe else original
        err = stderr.encode("utf-8") if kwargs.get("text") is not True else stderr
        return subprocess.CompletedProcess(argv, code, b"" if kwargs.get("text") is not True else "", err if not is_probe else b"")

    return fake_run, calls


def _own_repo(test: unittest.TestCase) -> Path:
    """A fresh git repository this account owns. The real-git tests use it instead of the lane checkout, which can belong to another
    account (a sandbox user), and git then refuses it as "dubious ownership" (374c6f04-A4): that refusal is the feature, not the fixture."""
    if shutil.which("git") is None:
        test.skipTest("git is not on PATH")
    tmp = tempfile.TemporaryDirectory(prefix="pec-own-repo-")
    test.addCleanup(tmp.cleanup)
    done = _git(Path(tmp.name), "init", "-q")
    assert done.returncode == 0, done.stderr
    return Path(tmp.name)


class _NamedRoot:
    """A ``repo_root`` stand-in whose resolved path is exactly ``text``. A POSIX directory literally named ``*`` cannot be created on Windows,
    and ``Path.resolve()`` would re-spell it there, so the path seam is this object: ``run_git`` only needs ``str()``, ``resolve().as_posix()``
    and (for the config witness, patched out in these tests) ``/``."""

    def __init__(self, text: str) -> None:
        self.text = text

    def resolve(self) -> "_NamedRoot":
        return self

    def as_posix(self) -> str:
        return self.text

    def __str__(self) -> str:
        return self.text

    def __truediv__(self, other: str) -> Path:
        return Path(self.text) / other


def _foreign_owner_environment(test: unittest.TestCase, cleaned: dict[str, str]) -> dict[str, str]:
    """The git environment under which git believes a checkout belongs to another account AND nobody has listed it as safe.

    r4 (CI ubuntu shard 3/7, windows shard 3/8): ``GIT_TEST_ASSUME_DIFFERENT_OWNER=1`` alone is not enough on a hosted runner.
    ``actions/checkout`` (``set-safe-directory: true``, the default) writes ``safe.directory = <the workspace>`` into the runner's GLOBAL git
    config, and git honours that entry before it checks the owner, so the plain probe reads the checkout and there is no foreign owner to
    refuse. The code was right (a checkout its operator has marked safe is not a refusal); the fixture inherited the operator's config.
    A foreign-owned checkout in the real failure is one nobody has marked safe, so the fixture says that explicitly: the global config is an
    empty file and the system config is off (``GIT_CONFIG_GLOBAL`` / ``GIT_CONFIG_NOSYSTEM``, git 2.32+), put in through the same seam as
    the owner hook because ``run_git`` strips every ``GIT_*`` variable it inherits."""
    tmp = tempfile.TemporaryDirectory(prefix="pec-gitcfg-")
    test.addCleanup(tmp.cleanup)
    empty = Path(tmp.name) / "empty-global-config"
    empty.write_text("", encoding="utf-8")
    return dict(cleaned, GIT_TEST_ASSUME_DIFFERENT_OWNER="1", GIT_CONFIG_GLOBAL=str(empty), GIT_CONFIG_NOSYSTEM="1")


class ForeignGitStateTests(unittest.TestCase):
    """71de8ab6-A4: admission judges the -RepoRoot checkout, never a checkout an inherited GIT_* variable names."""

    @classmethod
    def setUpClass(cls) -> None:
        if shutil.which("git") is None:
            raise unittest.SkipTest("git is not on PATH")
        cls._tmp = tempfile.TemporaryDirectory(prefix="pec-git-")
        cls.addClassCleanup(cls._tmp.cleanup)
        base = Path(cls._tmp.name)
        # Checkout A: the real manifest and the real archive bytes on disk, but the archive is NOT in A's index.
        cls.repo_a = base / "checkout-a"
        (cls.repo_a / MANIFEST_REL).parent.mkdir(parents=True)
        (cls.repo_a / ARCHIVE_REL).parent.mkdir(parents=True)
        shutil.copy2(ROOT / MANIFEST_REL, cls.repo_a / MANIFEST_REL)
        shutil.copy2(ROOT / ARCHIVE_REL, cls.repo_a / ARCHIVE_REL)
        for step in (["init", "-q"], ["config", "user.email", "t@example.invalid"], ["config", "user.name", "t"],
                     ["add", "--", str(MANIFEST_REL).replace("\\", "/")], ["commit", "-q", "-m", "manifest only"]):
            done = _git(cls.repo_a, *step)
            assert done.returncode == 0, (step, done.stderr)
        # Checkout B (this worktree) tracks the archive: its index and git dir are the "foreign" state.
        index =_git(ROOT, "rev-parse", "--path-format=absolute", "--git-path", "index")
        gitdir = _git(ROOT, "rev-parse", "--path-format=absolute", "--git-dir")
        common = _git(ROOT, "rev-parse", "--path-format=absolute", "--git-common-dir")
        assert index.returncode == 0 and gitdir.returncode == 0 and common.returncode == 0, (index.stderr, gitdir.stderr, common.stderr)
        cls.foreign_common_dir = common.stdout.strip()
        cls.foreign_index = index.stdout.strip()
        cls.foreign_git_dir = gitdir.stdout.strip()
        tracked = _git(ROOT, "ls-files", "--error-unmatch", "--", str(ARCHIVE_REL).replace("\\", "/"))
        assert tracked.returncode == 0, "the foreign checkout must track the archive for this test to mean anything"

    def setUp(self) -> None:
        self._out = tempfile.TemporaryDirectory(prefix="pec-out-")
        self.addCleanup(self._out.cleanup)
        self.out = Path(self._out.name)

    def _assert_refused_as_untracked(self, run: subprocess.CompletedProcess) -> None:
        self.assertEqual(run.returncode, 1, f"admitted on a foreign index: {run.stdout}{run.stderr}")
        self.assertIn("must be Git-tracked", run.stderr)
        self.assertEqual(list(self.out.iterdir()), [], "a refused admission must install nothing")

    def test_the_untracked_checkout_is_refused_with_a_clean_environment(self) -> None:
        self._assert_refused_as_untracked(_run_cli(self.repo_a, self.out, {}))

    def test_an_inherited_git_index_file_never_admits_an_untracked_archive(self) -> None:
        self._assert_refused_as_untracked(_run_cli(self.repo_a, self.out, {"GIT_INDEX_FILE": self.foreign_index}))

    def test_an_inherited_git_dir_never_admits_an_untracked_archive(self) -> None:
        self._assert_refused_as_untracked(_run_cli(self.repo_a, self.out, {"GIT_DIR": self.foreign_git_dir}))

    def test_every_repo_locating_variable_is_ignored(self) -> None:
        env = {
            "GIT_INDEX_FILE": self.foreign_index,
            "GIT_DIR": self.foreign_git_dir,
            "GIT_WORK_TREE": str(self.repo_a),  # with GIT_DIR: B's index, A's work tree (a work tree outside cwd would error and prove nothing)
            "GIT_COMMON_DIR": self.foreign_common_dir,
            "GIT_OBJECT_DIRECTORY": str(Path(self.foreign_common_dir) / "objects"),
            "GIT_ALTERNATE_OBJECT_DIRECTORIES": str(Path(self.foreign_common_dir) / "objects"),
        }
        self._assert_refused_as_untracked(_run_cli(self.repo_a, self.out, env))

    def test_a_tracked_checkout_is_still_admitted_with_foreign_variables_set(self) -> None:
        # Positive control: removing GIT_* must not break the honest path. This worktree tracks the archive, so a clean run is admitted
        # even while GIT_INDEX_FILE names an unrelated (checkout A) index.
        a_index = _git(self.repo_a, "rev-parse", "--path-format=absolute", "--git-path", "index").stdout.strip()
        run = _run_cli(ROOT, self.out, {"GIT_INDEX_FILE": a_index})
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(json.loads(run.stdout)["payload_id"], PAYLOAD_ID)


class SharedGitHelperTests(unittest.TestCase):
    """One helper starts every git child of the extractor, and the wrapper strips by the same rule."""

    def test_the_helper_drops_every_git_variable_in_any_case_and_keeps_the_rest(self) -> None:
        from tools.repo_hygiene import git_env  # noqa: PLC0415 - the module under test must exist

        source = {"GIT_INDEX_FILE": "x", "git_dir": "y", "Git_Work_Tree": "z", "GIT_TRACE2_EVENT": "t", "PATH": "p", "GITHUB_TOKEN": "keep"}
        cleaned = git_env.clean_git_environment(source)
        self.assertEqual(cleaned, {"PATH": "p", "GITHUB_TOKEN": "keep"})
        self.assertEqual(source["GIT_INDEX_FILE"], "x", "the caller's mapping is never mutated")

    def test_no_process_is_spawned_by_the_extractor_or_its_library_except_through_the_helper(self) -> None:
        # adversary 4703cce6-A3: the first guard only saw `subprocess.<fn>([\"git\", ...])`; an aliased import or a command held in a
        # variable passed it. Now ANY spawn API reached by module, alias or from-import is an offender in these two files.
        offenders = [f"{path.name}:{line}" for path in (EXTRACTOR, PAYLOADS)
                     for line in _spawn_lines(path.read_text(encoding="utf-8"))]
        self.assertEqual(offenders, [], "start git through tools.repo_hygiene.git_env.run_git so GIT_* never reaches the child")

    def test_the_spawn_guard_sees_every_way_of_reaching_a_spawn_api(self) -> None:
        for label, source in {
            "direct": "import subprocess\nsubprocess.run(['git', 'ls-files'])\n",
            "variable": "import subprocess\ncmd = ['git']\nsubprocess.check_output(cmd)\n",
            "from-import alias": "from subprocess import run as raw_git\nraw_git(['git'], stdout=-1)\n",
            "module alias": "import subprocess as sp\nsp.Popen(['git'])\n",
            "bound to a name": "import subprocess\nspawn = subprocess.run\nspawn(['git', 'ls-files'], creationflags=0x08000000)\n",
            "getattr": "import subprocess\nrun = getattr(subprocess, 'run')\nrun(['git'])\n",
            "star import": "from subprocess import *\nrun(['git'])\n",
            # r2, adversary ae420fb4-A3: the module reached through an assignment (the class: any use of the module that is not `<module>.<attr>`)
            "assigned module alias": "import subprocess\nsp = subprocess\nsp.run(['git', '--version'], creationflags=0x08000000)\n",
            "alias of an alias": "import subprocess as s\nt = s\nu = t\nu.Popen(['git'])\n",
            "annotated alias": "import subprocess\nsp: object = subprocess\nsp.check_output(['git'])\n",
            "chained assignment": "import subprocess\na = b = subprocess\nb.call(['git'])\n",
            "walrus alias": "import subprocess\n(sp := subprocess).run(['git'])\n",
            "module passed to a function": "import subprocess\ndef go(m):\n    return m.run(['git'])\ngo(subprocess)\n",
            "module held in a container": "import subprocess\nbox = [subprocess]\nbox[0].run(['git'])\n",
            # 4636af7f-A4 (advisory, inside this file's scope): namespace access reaches a spawn API without naming it
            "module namespace": "import subprocess\nsubprocess.__dict__['run'](['git', 'ls-files'], creationflags=0x08000000)\n",
            "namespace by from-import": "from subprocess import __dict__ as api\napi['run'](['git'])\n",
            "attribute lookup method": "import subprocess\nsubprocess.__getattribute__('run')(['git'])\n",
            "vars of the module": "import subprocess\nvars(subprocess)['Popen'](['git'])\n",
            # 374c6f04-A2 (minor, same file): a module reached by a dynamic importer never enters `modules`; the importer is the offender
            "importlib.import_module": "import importlib\nsp = importlib.import_module('subprocess')\nsp.run(['git', '--version'], creationflags=0x08000000)\n",
            "from importlib import": "from importlib import import_module as im\nim('subprocess').run(['git'])\n",
            # a9b9404e-A3 (minor, same file): the importer's argument need not be one literal; the call itself is the offender
            "__import__ with a built name": "__import__('sub' + 'process').run(['git', 'ls-files'], creationflags=0x08000000)\n",
            "__import__ with a variable": "name = 'subprocess'\n__import__(name).run(['git'])\n",
            # 8de77872-A2 (minor): the importer NAMED, not only called
            "__import__ bound to a name": "loader = __import__\nloader('subprocess').run(['git', '--version'], creationflags=0x08000000)\n",
            "__import__ through a container": "box = [__import__]\nbox[0]('subprocess').run(['git'])\n",
            # 427911b3-A2 (minor): the importer reached as an ATTRIBUTE of the builtins module, or from-imported under another name
            "builtins.__import__": "import builtins\nsp = builtins.__import__('subprocess')\nsp.run(['git', '--version'], creationflags=0x08000000)\n",
            "from builtins import __import__": "from builtins import __import__ as load\nsp = load('subprocess')\nsp.run(['git', '--version'], creationflags=0x08000000)\n",
            "__import__ as an attribute of any object": "import sys\nsp = sys.modules['builtins'].__import__('subprocess')\nsp.run(['git'])\n",
            # 6b1950a7-A2 (minor): the module re-exported by another module (git_env keeps `subprocess` in its namespace)
            "from <module> import subprocess": "from tools.repo_hygiene.git_env import subprocess as sp\nsp.run(['git', 'ls-files'], creationflags=0x08000000)\n",
            # 6b1950a7-A3 / a8a89550-A3 (minor): the module looked up by NAME in the interpreter's module table
            "sys.modules subscript": "import sys\nsys.modules['subprocess'].run(['git', 'ls-files'], creationflags=0x08000000)\n",
            "sys.modules.get": "import sys\nsys.modules.get('subprocess').run(['git'])\n",
            "<module>.subprocess attribute":"import tools.repo_hygiene.git_env as g\ng.subprocess.run(['git', 'ls-files'], creationflags=0x08000000)\n",
            # r6 (adversary sol-r5 hardening, test line 90): the module table looked up by a COMPUTED name. The class is the table itself
            # (`sys.modules`, however its key is built), not the spelling of one key.
            "sys.modules with a computed name": "import sys\nname = 'sub' + 'process'\nsys.modules[name].run(['git', '--version'])\n",
            "sys.modules.get with a computed name": "import sys\nsys.modules.get(''.join(['sub', 'process'])).run(['git'])\n",
            "from sys import modules": "from sys import modules as table\ntable['sub' + 'process'].run(['git'])\n",
            "sys.modules bound to a name": "import sys\ntable = sys.modules\ntable['sub' + 'process'].run(['git'])\n",
            "vars(sys)": "import sys\nvars(sys)['modules']['sub' + 'process'].run(['git'])\n",
            "getattr(sys, computed)": "import sys\ngetattr(sys, 'mod' + 'ules')['sub' + 'process'].run(['git'])\n",
            "sys.__dict__": "import sys\nsys.__dict__['modules']['sub' + 'process'].run(['git'])\n",
            # adversary d3892cc2-A1 (minor, introduced, same scanner): the table's owner reached under another NAME is the same class as the
            # module alias rows above: any bare use of `sys` (not `sys.<attr>`) hands it on under a name this scan does not follow
            "sys under an alias": "import sys as system\nvars(system)['modules']['sub' + 'process'].run(['git', '--version'])\n",
            "sys assigned to a name": "import sys\ns = sys\nvars(s)['modules']['sub' + 'process'].run(['git'])\n",
            "sys alias __dict__": "import sys as system\nsystem.__dict__['modules']['sub' + 'process'].run(['git'])\n",
            "sys passed to a function": "import sys\ndef go(m):\n    return m.modules['sub' + 'process']\ngo(sys).run(['git'])\n",
        }.items():
            with self.subTest(label):
                self.assertGreaterEqual(len(_spawn_lines(source)), 1, source)
        self.assertEqual(_spawn_lines("import subprocess\ntry:\n    pass\nexcept subprocess.CalledProcessError:\n    pass\n"), [])

    def test_the_wrapper_removes_the_same_prefix_the_helper_does(self) -> None:
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        self.assertTrue(_wrapper_strips_prefix(MODULE.read_text(encoding="utf-8"), git_env.GIT_ENV_PREFIX),
                        "the wrapper's GIT_* strip drifted from git_env.GIT_ENV_PREFIX")

    def test_the_prefix_guard_ignores_a_commented_out_rule(self) -> None:
        live = "foreach ($n in @($e.Keys)) { if ([string]$n -like 'GIT_*') { [void]$e.Remove([string]$n) } }\n"
        self.assertTrue(_wrapper_strips_prefix(live, "GIT_"))
        self.assertFalse(_wrapper_strips_prefix("# " + live, "GIT_"))
        self.assertFalse(_wrapper_strips_prefix("# disabled old rule: -like 'GIT_*' .Remove(\n", "GIT_"))
        self.assertFalse(_wrapper_strips_prefix("<#\n" + live + "#>\n", "GIT_"))
        self.assertFalse(_wrapper_strips_prefix(live.replace("GIT_", "GITX_"), "GIT_"))

    # r2 STOP RULE. adversary 4703cce6-A1 made r1 carry inherited `safe.directory` entries across the GIT_* strip so a checkout owned by another
    # account (a sandbox user, "dubious ownership", git exit 128) stayed admissible; four adversary passes then found four more ways for the
    # hand-written copy of git's GIT_CONFIG_* parsing to disagree with git (cap, huge count, `+1`, wrapped negative count, final-LF names,
    # case-folded duplicates). No GIT_* variable, config ones included, reaches a git child any more: the carry-over code is gone, and the
    # other-owner checkout gets a typed refusal that names the remedy (OwnershipRefusalTests below).
    def test_no_inherited_git_variable_reaches_a_git_child_config_ones_included(self) -> None:
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        for name in ("git_config_environment", "parse_git_config_count", "safe_directory_config_args"):
            self.assertFalse(hasattr(git_env, name), f"git_env.{name} is the carry-over the STOP RULE removed")
        inherited = {
            "GIT_INDEX_FILE": "C:/foreign/index", "GIT_DIR": "C:/foreign/.git", "GIT_CONFIG_COUNT": "2",
            "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "C:/repo", "GIT_CONFIG_KEY_1": "core.worktree",
            "GIT_CONFIG_VALUE_1": "C:/x", "GIT_CONFIG_GLOBAL": "C:/g", "GIT_CONFIG_SYSTEM": "C:/s", "GIT_CONFIG_PARAMETERS": "'core.bare=x'",
            "git_config_key_9": "safe.directory", "G\u0131T_CONFIG_COUNT": "1",
        }
        fake_run, seen = _fake_git(0, "", as_bytes=True)
        with mock.patch.dict(os.environ, dict(os.environ, **inherited), clear=True), mock.patch.object(git_env.subprocess, "run", fake_run):
            git_env.run_git(Path("C:/repo"), "ls-files")
        self.assertEqual(seen["argv"], ["git", "-C", str(Path("C:/repo")), "ls-files"])
        self.assertEqual([name for name in seen["env"] if name.upper().startswith("GIT_")], [])
        self.assertTrue(seen["env"], "the rest of the environment (PATH, SystemRoot, ...) still reaches the child")

    def test_a_large_or_odd_inherited_config_set_changes_nothing_for_real_git(self) -> None:
        # adversary ae420fb4-A1 / A2 / 4636af7f-A1..A3, one class: whatever GIT_CONFIG_* an environment carries (1600 entries that made a
        # 42297-character command line, a count git refuses, a wrapped negative count, final-LF names, case-folded duplicates), the child's
        # command line is the same short one and real git answers about the -C checkout. Nothing is parsed, so nothing can disagree with git.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        big = {"GIT_CONFIG_COUNT": "1600"}
        for index in range(1600):
            big[f"GIT_CONFIG_KEY_{index}"] = "safe.directory"
            big[f"GIT_CONFIG_VALUE_{index}"] = f"C:/r{index}"
        odd = [
            dict(GIT_CONFIG_COUNT="1x", GIT_CONFIG_KEY_0="safe.directory", GIT_CONFIG_VALUE_0="C:/r"),
            dict(GIT_CONFIG_COUNT="-4294967295", GIT_CONFIG_KEY_0="safe.directory", GIT_CONFIG_VALUE_0="C:/r"),
            dict(GIT_CONFIG_COUNT="+1", **{"GIT_CONFIG_KEY_0\n": "safe.directory", "GIT_CONFIG_VALUE_0": "C:/r"}),
            dict(GIT_CONFIG_COUNT="2", GIT_CONFIG_KEY_0="core.bare", GIT_CONFIG_VALUE_0="not-a-bool"),
            {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "C:/r", "git_config_count": "2"},
        ]
        base = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
        real_run = subprocess.run
        repo = _own_repo(self)
        for label, inherited in [("1600 entries", big)] + [(f"odd {number}", env) for number, env in enumerate(odd)]:
            with self.subTest(label):
                seen = {}

                def spy(argv, **kwargs):
                    seen["argv"] = list(argv)
                    return real_run(argv, **kwargs)

                try:
                    with mock.patch.dict(os.environ, dict(base, **inherited), clear=True), mock.patch.object(git_env.subprocess, "run", spy):
                        done = git_env.run_git(repo, "rev-parse", "--is-inside-work-tree", text=True)
                except ValueError as exc:  # a name with a newline cannot be put in this process's environment on every platform
                    self.skipTest(f"cannot set that variable here: {exc}")
                self.assertEqual((done.returncode, done.stdout.strip()), (0, "true"), done.stderr)
                self.assertLess(len(subprocess.list2cmdline(seen["argv"])), 300, "the command line does not depend on the inherited config")
                self.assertNotIn("-c", seen["argv"])


class OwnershipRefusalTests(unittest.TestCase):
    """r2 STOP RULE: a -RepoRoot checkout owned by another account is refused with ``git-ownership-refused`` and the remedy
    ``git config --global --add safe.directory <path>`` (it used to read as "must be Git-tracked", or be carried through by hand-written config
    parsing). Every other git failure keeps its plain return code."""

    def test_a_failure_git_itself_lifts_with_safe_directory_is_the_typed_refusal_whatever_it_printed(self) -> None:
        # r3 (a9b9404e-A1): git decides, not its words. Exit 128, the same checkout unreadable without `safe.directory=<this path>` and readable
        # with it, is an ownership refusal even when git printed nothing recognisable (a localized git, an empty stderr).
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        # r4 (CI ubuntu shard 3/7): the checkout is a REAL directory and the expected value is its resolved path. The r3 fixture was the
        # Windows-literal ``C:/some/checkout``; ``Path.resolve()`` on POSIX joins a path with no drive meaning to the cwd
        # (``/home/runner/work/.../C:/some/checkout``), so the assertion held on Windows only. The code was right (the pair names the path
        # the way git resolves it); the fixture named a path that is not "this exact checkout" on POSIX. Same assertion, a path that is.
        with tempfile.TemporaryDirectory(prefix="pec-lift-") as checkout_name:
            checkout = Path(checkout_name)
            resolved = checkout.resolve().as_posix()
            for stderr in ("", "fatal: Eigentuemer des Repositorys ist nicht der aktuelle Benutzer\n", *OWNERSHIP_STDERR):
                for as_text in (False, True):
                    with self.subTest(stderr=stderr[:40], as_text=as_text):
                        fake_run, calls = _scripted_git(128, plain_probe=128, safe_probe=0, stderr=stderr)
                        with mock.patch.object(git_env.subprocess, "run", fake_run):
                            with self.assertRaises(git_env.GitOwnershipRefusal) as caught:
                                git_env.run_git(checkout, "ls-files", text=as_text)
                        message = str(caught.exception)
                        self.assertIsInstance(caught.exception, OSError, "callers that already catch OSError turn it into their own refusal")
                        self.assertIn(TOKEN_OWNERSHIP, message)
                        self.assertIn(REMEDY, message)
                        self.assertIn(resolved, message)
                        probes = [c for c in calls if any(str(a).startswith("safe.directory=") for a in c)]
                        self.assertEqual(len(probes), 1, "exactly one probe carries safe.directory")
                        self.assertIn(f"safe.directory={resolved}", probes[0], "the pair names this exact checkout, never `*`")
                        self.assertTrue(Path(resolved).is_absolute(), "git reads a safe.directory value only when it is an absolute path")
                        self.assertNotIn("safe.directory=*", [str(a) for c in calls for a in c])

    def test_the_refusal_text_is_a_conditional_not_a_claim_about_the_owner(self) -> None:
        # r5 (hub ruling on a8a89550-A1 / A2): the refusal is built from probes run at different moments, and no finite probe set or stat witness
        # shows that a checkout's own config held still between them (a writer with access to that config can flap a value, or restore a file
        # and its mtime). So the text says what the probes INDICATE, names the remedy, and says what it means when the remedy does not help,
        # instead of asserting "owned by another account". Token, exit code and type stay as callers key on them.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        with tempfile.TemporaryDirectory(prefix="pec-cond-") as checkout_name:
            checkout = Path(checkout_name)
            resolved = checkout.resolve().as_posix()
            fake_run, _calls = _scripted_git(128, plain_probe=128, safe_probe=0)
            with mock.patch.object(git_env.subprocess, "run", fake_run):
                with self.assertRaises(git_env.GitOwnershipRefusal) as caught:
                    git_env.run_git(checkout, "ls-files")
            message = str(caught.exception)
            self.assertTrue(message.startswith(f"{TOKEN_OWNERSHIP}: "), "the stable token still leads the text")
            self.assertIn(f"probes indicate an ownership refusal for {resolved}", message, "a conditional: what the probes indicate, for this exact path")
            self.assertIn(f'{REMEDY} "{resolved}"', message, "the remedy is still named")
            self.assertIn("if adding safe.directory does not help", message, "the text says what it means when the remedy fails")
            self.assertIn("changed during the probes", message, "and names the other cause it cannot rule out")
            self.assertIn("nothing was admitted", message)
            self.assertNotIn("config --global safe.directory", message, "the replace form (exit 5 on a multivalued key) is not the remedy")
            for claim in ("because it is owned by another account", "is owned by another account", "git will not read"):
                self.assertNotIn(claim, message, f"no definite claim about the owner: {claim!r}")

    def test_a_path_a_shell_reads_specially_is_never_put_in_a_pasteable_command_line(self) -> None:
        # r5 (adversary 74003aa4-A1): the remedy used to wrap every path in double quotes, which PowerShell and POSIX shells still expand
        # (`$repo`, a backtick, `$(...)`, `%VAR%`), so the pasted command appended a different path and the checkout stayed refused. A path
        # made only of characters no common shell reads specially keeps the command line; any other path is named on its own line, as the
        # value to append, and the text says it is left unquoted on purpose. The path is never put inside quotes that would be wrong somewhere.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        with tempfile.TemporaryDirectory(prefix="pec-shell-") as base_name:
            for leaf in ("plain dir-1", "has$repo", "has`tick", "has$(x)", "has%PATH%", "has'quote", "has!bang", "has&amp"):
                checkout = Path(base_name) / leaf
                try:
                    checkout.mkdir()
                except OSError:
                    continue  # this platform cannot name a directory that way
                resolved = checkout.resolve().as_posix()
                with self.subTest(leaf=leaf):
                    fake_run, _calls = _scripted_git(128, plain_probe=128, safe_probe=0)
                    with mock.patch.object(git_env.subprocess, "run", fake_run):
                        with self.assertRaises(git_env.GitOwnershipRefusal) as caught:
                            git_env.run_git(checkout, "ls-files")
                    message = str(caught.exception)
                    self.assertIn(resolved, message, "the exact path is always named")
                    self.assertTrue(message.startswith(f"{TOKEN_OWNERSHIP}: "))
                    if leaf == "plain dir-1":
                        self.assertIn(f'{REMEDY} "{resolved}"', message, "a path no shell reads specially keeps the command line")
                    else:
                        self.assertNotIn(f'"{resolved}"', message, "no quotes that expand or mangle this path in some shell")
                        self.assertNotIn(f"'{resolved}'", message)
                        self.assertNotIn(f"{REMEDY} {resolved}", message, "no pasteable command line carrying this path")
                        self.assertIn(f"{REMEDY} <path>", message, "the command is named with a placeholder, never with this path inside it")
                        self.assertIn("quote it for your shell", message)

    def test_a_checkout_path_git_would_read_as_a_wildcard_is_never_probed_or_recommended(self) -> None:
        # r6 (adversary sol-r5 blocker, ``git_env.py:176``): git does not read every ``safe.directory`` value literally. ``*`` trusts every
        # repository, and a value ending in ``/*`` trusts every repository beneath that directory (git 2.46+). A POSIX checkout literally named
        # ``/srv/checkouts/*`` made the probe pair, and the remedy text, a grant for all of ``/srv/checkouts``. The class: a value built from
        # the path is only "this exact checkout" when git reads it literally. When it would not, there is no lifted probe and no remedy:
        # the failure keeps its plain return code (the safe direction, the caller still refuses). doctrine recall: a guard that tests for a
        # literal and a consumer that tests for a pattern disagree (TRAPS 2026-09-22).
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        for text in ("/srv/checkouts/*", "/srv/*", "/*", "/srv/a/*/b/*", "/srv/checkouts/*/", "*", "~/checkout", "%(prefix)/checkout", "relative/dir"):
            with self.subTest(path=text):
                fake_run, calls = _scripted_git(128, plain_probe=128, safe_probe=0)
                with mock.patch.object(git_env.subprocess, "run", fake_run), mock.patch.object(git_env, "_config_witness", return_value=()):
                    done = git_env.run_git(_NamedRoot(text), "ls-files")
                self.assertEqual(done.returncode, 128, "the failure keeps its return code; it is not relabelled as an ownership refusal")
                self.assertEqual([c for c in calls if any(str(a).startswith("safe.directory=") for a in c)], [],
                                 "no probe carries a safe.directory value git would read as more than this checkout")
        # control: a literal POSIX path with a space is still the typed refusal, so the guard has not simply stopped classifying
        fake_run, calls = _scripted_git(128, plain_probe=128, safe_probe=0)
        with mock.patch.object(git_env.subprocess, "run", fake_run), mock.patch.object(git_env, "_config_witness", return_value=()):
            with self.assertRaises(git_env.GitOwnershipRefusal) as caught:
                git_env.run_git(_NamedRoot("/srv/plain dir"), "ls-files")
        self.assertIn(f'{REMEDY} "/srv/plain dir"', str(caught.exception))

    def test_a_safe_directory_value_the_helper_calls_literal_never_trusts_more_than_that_checkout_in_real_git(self) -> None:
        # r6, differential against git itself (not a hand-written copy of git's parser, which is how r1 failed four times): for each candidate
        # value, ask REAL git which of two sibling checkouts it trusts under a foreign owner. Whatever the helper calls literal must trust
        # exactly the one checkout it names; the wildcard spellings must be the ones it refuses (and git must really read them as grants, or
        # the guard would be guarding nothing).
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        if shutil.which("git") is None:
            self.skipTest("git is not on PATH")
        version = re.search(r"(\d+)\.(\d+)", _git(ROOT, "--version").stdout)
        if version is None or (int(version.group(1)), int(version.group(2))) < (2, 46):
            self.skipTest("git before 2.46 does not read a trailing /* as a subtree grant")
        with tempfile.TemporaryDirectory(prefix="pec-trust-") as parent_name:
            parent = Path(parent_name).resolve()
            sibling_a, sibling_b = parent / "a", parent / "b"
            for sibling in (sibling_a, sibling_b):
                sibling.mkdir()
                self.assertEqual(_git(sibling, "init", "-q").returncode, 0)
            env = _foreign_owner_environment(self, {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")})

            def trusted(value: str, checkout: Path) -> bool:
                done = subprocess.run(["git", "-C", str(checkout), "-c", f"safe.directory={value}", "rev-parse", "--git-dir"],
                                      capture_output=True, text=True, env=env, timeout=300)
                return done.returncode == 0

            self.assertFalse(trusted("", sibling_a), "control: the foreign owner is refused with no exception")
            self.assertTrue(trusted(sibling_a.as_posix(), sibling_a), "control: the exact value trusts its own checkout")
            self.assertFalse(trusted(sibling_a.as_posix(), sibling_b), "control: and not the sibling")
            self.assertTrue(trusted(parent.as_posix() + "/*", sibling_a) and trusted(parent.as_posix() + "/*", sibling_b),
                            "the oracle: git reads a trailing /* as a grant for every checkout beneath the directory")
            self.assertTrue(trusted("*", sibling_b), "the oracle: git reads * as a grant for every checkout")
            for value in (sibling_a.as_posix(), parent.as_posix() + "/*", parent.as_posix() + "/a/*", "*", "~/a", "a"):
                with self.subTest(value=value):
                    if git_env._safe_directory_value_is_literal(value):
                        self.assertEqual((trusted(value, sibling_a), trusted(value, sibling_b)), (True, False),
                                        "a value called literal trusts exactly the checkout it names")
            self.assertTrue(git_env._safe_directory_value_is_literal(sibling_a.as_posix()))
            for value in (parent.as_posix() + "/*", "*", "/*", "~/a", "%(prefix)/a", "a/b"):
                self.assertFalse(git_env._safe_directory_value_is_literal(value), value)

    def test_a_git_failure_that_is_not_an_ownership_refusal_keeps_its_return_code(self) -> None:
        # r3 (a9b9404e-A1): text that QUOTES git's ownership line, however it got there, relabels nothing while the checkout is readable.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        for stderr in (*NOT_OWNERSHIP_STDERR, *OWNERSHIP_STDERR):
            with self.subTest("readable checkout, failing command", stderr=stderr[:40]):
                fake_run, calls = _scripted_git(128, plain_probe=0, safe_probe=0, stderr=stderr)
                with mock.patch.object(git_env.subprocess, "run", fake_run):
                    done = git_env.run_git(Path("C:/some/checkout"), "ls-files")
                self.assertEqual(done.returncode, 128)
                self.assertFalse(any(str(a).startswith("safe.directory=") for c in calls for a in c),
                                 "a checkout the plain probe can read is never re-run with safe.directory")
            with self.subTest("unreadable even with safe.directory", stderr=stderr[:40]):
                fake_run, _calls = _scripted_git(128, plain_probe=128, safe_probe=128, stderr=stderr)
                with mock.patch.object(git_env.subprocess, "run", fake_run):
                    self.assertEqual(git_env.run_git(Path("C:/some/checkout"), "ls-files").returncode, 128)
            for returncode in (0, 1, 2):
                with self.subTest("not git's fatal exit", stderr=stderr[:40], returncode=returncode):
                    fake_run, calls = _scripted_git(returncode, plain_probe=128, safe_probe=0, stderr=stderr)
                    with mock.patch.object(git_env.subprocess, "run", fake_run):
                        self.assertEqual(git_env.run_git(Path("C:/some/checkout"), "ls-files").returncode, returncode)
                    self.assertEqual(len(calls), 1, "only git's exit 128 is ever probed")

    def test_a_checkout_that_changes_state_between_the_probes_is_not_called_foreign_owned(self) -> None:
        # r3 pass 7 (8de77872-A1): the command and the plain probe fail for a reason that is NOT ownership (a bad config value in this account's
        # own checkout), another process repairs it, and the lifted probe then succeeds. 128 / 128 / 0 alone would claim a foreign owner. The
        # ownership claim needs the plain probe to fail again AFTER the lifted one succeeded: the checkout was unreadable on both sides of it.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        fake_run, calls = _scripted_git(128, plain_probe=[128, 0], safe_probe=0)
        with mock.patch.object(git_env.subprocess, "run", fake_run):
            done = git_env.run_git(Path("C:/some/checkout"), "ls-files")
        self.assertEqual(done.returncode, 128, "a state change between the probes keeps the command's own return code")
        self.assertEqual(len(calls), 4, "the command, the plain probe, the lifted probe, and the plain probe again")
        # a checkout that stays unreadable without the pair on both sides of the lifted probe is still foreign-owned
        fake_run, _calls = _scripted_git(128, plain_probe=[128, 128], safe_probe=0)
        with mock.patch.object(git_env.subprocess, "run", fake_run):
            with self.assertRaises(git_env.GitOwnershipRefusal):
                git_env.run_git(Path("C:/some/checkout"), "ls-files")

    def test_a_config_rewritten_and_restored_between_the_probes_is_not_called_foreign_owned(self) -> None:
        # r4 (427911b3-A1 / 6b1950a7-A1, introduced major): the probes read 128 / 128 / 0 / 128 because a writer REPAIRED the checkout's own
        # .git/config before the lifted probe and RESTORED the bad value before the last plain probe. No count of probes closes a state that
        # is put back, so the claim also needs the files git reads for this checkout to be the same files at the start and at the end of the
        # probes (a stat witness: inode, size and mtime; no git output is read). A rewrite in between, restored or not, is "the state moved",
        # and the failure keeps its plain return code. The rewrites below carry their own mtimes so the test does not depend on the clock.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        bad = "[core]\n\tbare = not-a-bool\n"
        good = "[core]\n\tbare = false\n"
        for label, flap in (("the config is rewritten and restored", True), ("the config does not move", False)):
            with self.subTest(label), tempfile.TemporaryDirectory(prefix="pec-flap-") as name:
                checkout = Path(name)
                (checkout / ".git").mkdir()
                config = checkout / ".git" / "config"
                config.write_text(bad, encoding="utf-8")
                writes = [0]

                def rewrite(text: str, config=config, writes=writes) -> None:
                    config.write_text(text, encoding="utf-8")
                    writes[0] += 1
                    stamp = 1_700_000_000_000_000_000 + writes[0] * 1_000_000_000
                    os.utime(config, ns=(stamp, stamp))

                plain_seen = [0]

                def fake_run(argv, **kwargs):
                    is_probe = list(argv[-2:]) == ["rev-parse", "--git-dir"]
                    has_safe = any(str(a).startswith("safe.directory=") for a in argv)
                    if not is_probe:
                        return subprocess.CompletedProcess(argv, 128, b"", b"")
                    if has_safe:
                        if flap:
                            rewrite(good)
                        return subprocess.CompletedProcess(argv, 0, b"", b"")
                    plain_seen[0] += 1
                    if plain_seen[0] == 2 and flap:
                        rewrite(bad)
                    return subprocess.CompletedProcess(argv, 128, b"", b"")

                with mock.patch.object(git_env.subprocess, "run", fake_run):
                    if flap:
                        done = git_env.run_git(checkout, "ls-files")
                        self.assertEqual(done.returncode, 128, "a state that moved between the probes keeps the command's own return code")
                    else:
                        with self.assertRaises(git_env.GitOwnershipRefusal):
                            git_env.run_git(checkout, "ls-files")

    def test_check_true_still_raises_called_process_error_and_the_ownership_refusal_wins(self) -> None:
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        fake_run, _calls = _scripted_git(1, plain_probe=128, safe_probe=0, stderr="error: something else\n")
        with mock.patch.object(git_env.subprocess, "run", fake_run):
            with self.assertRaises(subprocess.CalledProcessError):
                git_env.run_git(Path("C:/some/checkout"), "ls-files", check=True)
        fake_run, _calls = _scripted_git(128, plain_probe=128, safe_probe=0)
        with mock.patch.object(git_env.subprocess, "run", fake_run):
            with self.assertRaises(git_env.GitOwnershipRefusal):
                git_env.run_git(Path("C:/some/checkout"), "ls-files", check=True)
        fake_run, _calls = _scripted_git(128, plain_probe=0, safe_probe=0, stderr=NOT_OWNERSHIP_STDERR[0])
        with mock.patch.object(git_env.subprocess, "run", fake_run):
            with self.assertRaises(subprocess.CalledProcessError):
                git_env.run_git(Path("C:/some/checkout"), "ls-files", check=True)

    def test_the_helper_reads_no_git_output_to_classify_a_failure(self) -> None:
        # r3 class guard: the failure class was "classify by text". No line of git_env.py may read a child's stdout or stderr, and the regex
        # and decode helpers that served the text classifier are gone.
        source = (ROOT / "tools" / "repo_hygiene" / "git_env.py").read_text(encoding="utf-8")
        tree = ast.parse(source)
        reads = [node.lineno for node in ast.walk(tree) if isinstance(node, ast.Attribute) and node.attr in {"stderr", "stdout"}]
        self.assertEqual(reads, [], "git_env.py must not read a git child's output")
        self.assertNotIn("_OWNERSHIP_LINE", source)
        self.assertNotIn("import re", source)

    def test_real_git_keeps_the_return_code_of_a_failure_that_quotes_the_ownership_line(self) -> None:
        # a9b9404e-A1, the adversary's own input: a config VALUE with an embedded newline puts git's ownership line into git's own
        # `bad boolean config value` message. The checkout is this account's own, so the result is git's plain exit 128.
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        repo = _own_repo(self)
        quoted = "not-a-bool\nfatal: detected dubious ownership in repository at 'C:/unrelated'\ntrailer"
        done = git_env.run_git(repo, "-c", "safe.directory=*", "-c", f"core.bare={quoted}", "rev-parse", "HEAD", text=True)
        self.assertEqual(done.returncode, 128, done.stderr)
        self.assertIn("bad boolean", done.stderr)
        with self.assertRaises(subprocess.CalledProcessError):
            git_env.run_git(repo, "-c", "safe.directory=*", "-c", f"core.bare={quoted}", "rev-parse", "HEAD", check=True)

    def test_real_git_keeps_the_return_code_of_a_command_that_fails_in_a_readable_checkout(self) -> None:
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        done = git_env.run_git(_own_repo(self), "rev-parse", "--verify", "refs/heads/no-such-branch-xyz")
        self.assertEqual(done.returncode, 128)

    def test_the_extractor_exit_code_for_an_ownership_refusal_is_one_pinned_value(self) -> None:
        # r3 (a9b9404e-A2): the wrapper keys on this EXIT CODE, never on text in stderr; both ends carry the same number.
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        self.assertEqual(git_env.OWNERSHIP_EXIT_CODE, 75)
        match = re.search(r"^\s*\$ownershipExitCode\s*=\s*(\d+)\b", MODULE.read_text(encoding="utf-8"), re.MULTILINE)
        self.assertIsNotNone(match, "the wrapper names the extractor's ownership exit code in one variable")
        self.assertEqual(int(match.group(1)), git_env.OWNERSHIP_EXIT_CODE)
        self.assertNotRegex(MODULE.read_text(encoding="utf-8"), r"FAIL: \.\*\\bgit-ownership-refused", "the wrapper no longer matches stderr text for the token")

    def test_a_quoted_ownership_token_in_an_unrelated_extraction_error_exits_one_not_the_ownership_code(self) -> None:
        # a9b9404e-A2, the adversary's input: a manifest path that quotes the token is rejected by the CLI as an ordinary failure.
        import contextlib  # noqa: PLC0415
        import io  # noqa: PLC0415

        from tools.repo_hygiene import extract_vendored_native_payload as cli  # noqa: PLC0415

        manifest = json.loads((ROOT / MANIFEST_REL).read_text(encoding="utf-8"))
        for record in manifest["payloads"]:
            if record.get("id") == PAYLOAD_ID:
                record["path"] = f"/{TOKEN_OWNERSHIP}: x.zip"
        with tempfile.TemporaryDirectory(prefix="pec-spoof-") as name:
            base = Path(name)
            (base / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
            err = io.StringIO()
            with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
                code = cli.main(["--repo-root", str(base), "--manifest", str(base / "manifest.json"), "--payload-id", PAYLOAD_ID,
                                 "--archive-reference", "x.zip", "--output-dir", str(base / "out"), "--record-only"])
        self.assertEqual(code, 1, err.getvalue())
        self.assertIn(TOKEN_OWNERSHIP, err.getvalue(), "the quoted token reaches stderr, which is exactly why stderr cannot be the key")

    def test_real_git_on_a_checkout_owned_by_another_account_is_refused_with_the_remedy(self) -> None:
        # git's own test hook makes it believe the checkout belongs to someone else; run_git strips every GIT_* variable, so the hook is put in
        # through the same seam the strip uses.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        if shutil.which("git") is None:
            self.skipTest("git is not on PATH")
        foreign = _foreign_owner_environment(self, git_env.clean_git_environment())
        with mock.patch.object(git_env, "clean_git_environment", lambda env=None: dict(foreign)):
            with self.assertRaises(git_env.GitOwnershipRefusal) as caught:
                git_env.run_git(ROOT, "rev-parse", "HEAD")
        message = str(caught.exception)
        self.assertIn(TOKEN_OWNERSHIP, message)
        self.assertIn(f'{REMEDY} "{ROOT.as_posix()}"', message)
        self.assertEqual(git_env.run_git(_own_repo(self), "rev-parse", "--is-inside-work-tree", text=True).stdout.strip(), "true",
                         "a checkout its own account owns is fine")

    def test_a_checkout_its_operator_marked_safe_is_not_refused_even_when_git_thinks_another_account_owns_it(self) -> None:
        # r4 (CI ubuntu shard 3/7, windows shard 3/8): the condition the hosted runner is in. ``actions/checkout`` lists the workspace in the
        # GLOBAL ``safe.directory``; git then reads the checkout whatever its owner, the plain probe succeeds, and run_git must NOT call that a
        # refusal (the operator has already done what the remedy asks). This is the case the r3 real-git tests ran into by accident.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        repo = _own_repo(self)
        listed = repo.resolve().as_posix()
        with tempfile.TemporaryDirectory(prefix="pec-gitcfg-") as cfg_name:
            config = Path(cfg_name) / "global-config-with-the-checkout-marked-safe"
            config.write_text(f"[safe]\n\tdirectory = {listed}\n", encoding="utf-8")
            marked = dict(git_env.clean_git_environment(), GIT_TEST_ASSUME_DIFFERENT_OWNER="1", GIT_CONFIG_GLOBAL=str(config),
                          GIT_CONFIG_NOSYSTEM="1")
            with mock.patch.object(git_env, "clean_git_environment", lambda env=None: dict(marked)):
                done = git_env.run_git(repo, "rev-parse", "--is-inside-work-tree", text=True)
            self.assertEqual((done.returncode, done.stdout.strip()), (0, "true"), done.stderr)
            # and the same checkout with the entry absent IS the refusal, so the two cases differ only in what the operator configured
            unlisted = _foreign_owner_environment(self, git_env.clean_git_environment())
            with mock.patch.object(git_env, "clean_git_environment", lambda env=None: dict(unlisted)):
                with self.assertRaises(git_env.GitOwnershipRefusal):
                    git_env.run_git(repo, "rev-parse", "--is-inside-work-tree", text=True)

    def test_the_extractor_cli_refuses_with_the_typed_message_and_installs_nothing(self) -> None:
        import contextlib  # noqa: PLC0415
        import io  # noqa: PLC0415
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import extract_vendored_native_payload as cli  # noqa: PLC0415
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        if shutil.which("git") is None:
            self.skipTest("git is not on PATH")
        foreign = _foreign_owner_environment(self, git_env.clean_git_environment())
        with tempfile.TemporaryDirectory(prefix="pec-own-") as out_name:
            err = io.StringIO()
            with mock.patch.object(git_env, "clean_git_environment", lambda env=None: dict(foreign)):
                with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
                    code = cli.main(["--repo-root", str(ROOT), "--payload-id", PAYLOAD_ID, "--archive-reference", "ffmpegWin64.zip",
                                     "--output-dir", out_name, "--record-only", "--verify-installed"])
            self.assertEqual(code, git_env.OWNERSHIP_EXIT_CODE, err.getvalue())
            self.assertIn(TOKEN_OWNERSHIP, err.getvalue())
            self.assertIn(REMEDY, err.getvalue())
            self.assertNotIn("must be Git-tracked", err.getvalue(), "an ownership refusal is not an untracked-archive refusal")
            self.assertEqual(list(Path(out_name).iterdir()), [], "a refused admission must install nothing")


@unittest.skipUnless(PWSH and os.name == "nt", "the wrapper needs pwsh on Windows")
class OldExtractorRefusalTests(unittest.TestCase):
    """e9d903be-A3: an extractor that predates the new flags is refused with a typed, named token and installs nothing."""

    OLD_EXTRACTOR = (
        "import argparse, sys\n"
        "p = argparse.ArgumentParser()\n"
        "p.add_argument('--repo-root'); p.add_argument('--manifest'); p.add_argument('--payload-id', required=True)\n"
        "p.add_argument('--archive-reference', required=True); p.add_argument('--output-dir', required=True)\n"
        "p.add_argument('--verify-installed', action='store_true')\n"
        "p.parse_args()\n"
        "print('{\\n  \"payload_id\": \"ffmpeg-windows-x86_64\",\\n  \"installed\": []\\n}')\n"
    )

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="pec-old-")
        self.addCleanup(self._tmp.cleanup)
        self.base = Path(self._tmp.name)
        self.repo = self.base / "old-checkout"
        pkg = self.repo / "tools" / "repo_hygiene"
        pkg.mkdir(parents=True)
        (self.repo / "tools" / "__init__.py").write_text("", encoding="utf-8")
        (pkg / "__init__.py").write_text("", encoding="utf-8")
        self.extractor = pkg / "extract_vendored_native_payload.py"
        self.extractor.write_text(self.OLD_EXTRACTOR, encoding="utf-8")
        self.out = self.base / "out"

    def _install(self, repo: Path | None = None, archive: str = "ffmpegWin64.zip", payload: str = PAYLOAD_ID, env_extra: dict | None = None,
                 out: Path | None = None) -> dict:
        module = str(MODULE).replace("'", "''")
        script = (
            f"Import-Module '{module}' -Force\n"
            "$r = Install-PinnedVendoredPayload -RepoRoot $env:PEC_REPO -PayloadId $env:PEC_PAYLOAD -ArchiveReference $env:PEC_ARCHIVE "
            "-OutputDir $env:PEC_OUT -TimeoutSec 120\n"
            "$r | Select-Object ok, reason, refusal, exitCode, stderr, installed | ConvertTo-Json -Depth 4 -Compress\n"
        )
        env = dict(os.environ, PEC_REPO=str(repo or self.repo), PEC_OUT=str(out or self.out), PEC_PAYLOAD=payload, PEC_ARCHIVE=archive,
                   **(env_extra or {}))
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                              capture_output=True, text=True, timeout=600, env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def test_an_extractor_without_the_new_flags_is_refused_with_the_typed_token_and_its_path(self) -> None:
        result = self._install()
        self.assertFalse(result["ok"], result)
        self.assertEqual(result["refusal"], TOKEN)
        self.assertIn(TOKEN, result["reason"])
        # r4 (CI windows shard 4/8): the refusal names the extractor by FILE, not by one spelling of its path. The runner's TEMP is an 8.3 short
        # path (``C:\Users\RUNNER~1``) and the wrapper reported the long one (``C:\Users\runneradmin``): the same file. The wrapper's text is
        # untouched; the assertion now asks "is the named path this file" (``os.path.samefile``, which compares file identity).
        named = re.search(r"the extractor (.+?\.py) rejected the arguments", result["reason"])
        self.assertIsNotNone(named, "the refusal names the extractor it refused")
        self.assertTrue(os.path.samefile(named.group(1), self.extractor), f"the named path is not the refused extractor: {named.group(1)}")
        self.assertIn("--transaction-id", result["reason"], "the refusal names the cause")
        self.assertEqual(result["exitCode"], 2, "the extractor's own exit code is still reported")
        self.assertEqual(list(result["installed"] or []), [], "an old extractor is never admitted")
        self.assertEqual(list(self.out.iterdir()), [], "nothing is installed")

    def test_an_extractor_that_lacks_only_one_contract_flag_is_still_refused(self) -> None:
        self.extractor.write_text(self.OLD_EXTRACTOR.replace("p.parse_args()", "p.add_argument('--transaction-id')\np.parse_args()"), encoding="utf-8")
        result = self._install()
        self.assertEqual(result["refusal"], TOKEN, result)
        self.assertIn("--record-only", result["reason"])

    def test_a_current_extractor_failing_for_its_own_reason_is_not_called_unsupported(self) -> None:
        # A real, current extractor that refuses the request (wrong archive reference) exits 1 with its own message: no token.
        result = self._install(repo=ROOT, archive="notTheArchive.zip", out=self.base / "out2")
        self.assertFalse(result["ok"])
        self.assertEqual(result["exitCode"], 1)
        self.assertNotIn(TOKEN, result["reason"])

    def test_a_current_extractor_whose_argparse_rejects_a_value_is_not_called_unsupported(self) -> None:
        # adversary 4703cce6-A2: `-x` passes the wrapper's ValidatePattern, then argparse exits 2 ("expected one argument") on a CURRENT
        # extractor. That is a bad request, not an old extractor: no token, no claim that the checkout predates the contract.
        for archive, payload in (("-x", PAYLOAD_ID), ("ffmpegWin64.zip", "-x")):
            with self.subTest(archive=archive, payload=payload):
                result = self._install(repo=ROOT, archive=archive, payload=payload, out=self.base / f"out-{len(archive)}-{len(payload)}")
                self.assertFalse(result["ok"])
                self.assertEqual(result["exitCode"], 2)
                self.assertEqual(result["refusal"], "")
                self.assertNotIn(TOKEN, result["reason"])
                self.assertNotIn("predates", result["reason"])

    def test_the_wrapper_hands_the_extractor_no_git_variable_at_all(self) -> None:
        # r2 STOP RULE (replaces the r1 test that pinned the safe.directory carry-over, adversary 4703cce6-A1 / 7a2ddc0d-A3 / ae420fb4-A2):
        # GIT_CONFIG_COUNT / KEY_n / VALUE_n are stripped with the rest of GIT_*, whatever they hold, so the wrapper has no copy of git's
        # config parsing to get wrong. The rest of the environment still reaches the child.
        self.extractor.write_text(
            "import os, sys\n"
            "sys.stderr.write('SEEN=' + ','.join(f'{k}={os.environ[k]}' for k in sorted(os.environ) if k.upper().startswith('GIT_')) + ';')\n"
            "sys.stderr.write(' KEPT=' + str('GITHUB_TOKEN_KEEP' in os.environ) + ';\\n')\n"
            "sys.exit(3)\n", encoding="utf-8")

        def seen(env_extra: dict) -> tuple[str, str]:
            result = self._install(env_extra=dict(env_extra, GITHUB_TOKEN_KEEP="1"))
            return result["reason"].split("SEEN=", 1)[1].split(";", 1)[0], result["reason"].split("KEPT=", 1)[1].split(";", 1)[0]

        base = {"GIT_INDEX_FILE": "x", "GIT_DIR": "y", "GIT_TRACE": "z", "GIT_CONFIG_GLOBAL": "g"}
        for label, env in {
            "one safe.directory entry": dict(GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="safe.directory", GIT_CONFIG_VALUE_0="C:/r"),
            "mixed entries": dict(GIT_CONFIG_COUNT="3", GIT_CONFIG_KEY_0="core.bare", GIT_CONFIG_VALUE_0="not-a-bool", GIT_CONFIG_KEY_1="Safe.Directory",
                                  GIT_CONFIG_VALUE_1="C:/r", GIT_CONFIG_KEY_2="core.worktree", GIT_CONFIG_VALUE_2="C:/elsewhere"),
            "a count git refuses": dict(GIT_CONFIG_COUNT="1x", GIT_CONFIG_KEY_0="safe.directory", GIT_CONFIG_VALUE_0="C:/r"),
            "a padded count": dict(GIT_CONFIG_COUNT="0" * 5000 + "1", GIT_CONFIG_KEY_0="safe.directory", GIT_CONFIG_VALUE_0="C:/r"),
            "a count with a sign": dict(GIT_CONFIG_COUNT="+1", GIT_CONFIG_KEY_0="safe.directory", GIT_CONFIG_VALUE_0="C:/r"),
        }.items():
            with self.subTest(label):
                self.assertEqual(seen(dict(base, **env)), ("", "True"))
        self.assertNotIn("Get-PinnedPayloadGitConfigEnvironment", MODULE.read_text(encoding="utf-8"), "the carry-over function is gone")

    def _exit_with(self, code: int, stderr_line: str) -> dict:
        self.extractor.write_text("import sys\n" f"sys.stderr.write({stderr_line!r} + '\\n')\n" f"sys.exit({code})\n", encoding="utf-8")
        return self._install()

    def _exit_one_with(self, stderr_line: str) -> dict:
        return self._exit_with(1, stderr_line)

    def test_an_ownership_refusal_from_the_extractor_carries_the_typed_token_and_the_remedy(self) -> None:
        # r3 (a9b9404e-A2): the extractor's DEDICATED exit code (git_env.OWNERSHIP_EXIT_CODE, returned only for GitOwnershipRefusal) earns the
        # stable `refusal` token, whatever stderr says (a localized message, a different spelling); `reason` keeps the remedy line.
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        line = (f'vendored native payload extraction: FAIL: platform/qt/FFmpeg/ffmpegWin64.zip cannot verify Git tracking: {TOKEN_OWNERSHIP}: git\'s '
                f'probes indicate an ownership refusal for C:/other/checkout ("dubious ownership"); nothing was admitted. Remedy: run '
                f'`{REMEDY} "C:/other/checkout"` as the account that runs this tool, then retry; if adding safe.directory does not help, the cause '
                f'is something else (for example a config that changed during the probes); the failure still refuses and nothing is admitted.')
        result = self._exit_with(git_env.OWNERSHIP_EXIT_CODE, line)
        self.assertFalse(result["ok"], result)
        self.assertEqual(result["refusal"], TOKEN_OWNERSHIP)
        self.assertEqual(result["exitCode"], git_env.OWNERSHIP_EXIT_CODE)
        self.assertIn(TOKEN_OWNERSHIP, result["reason"])
        self.assertIn(f'{REMEDY} "C:/other/checkout"', result["reason"])
        self.assertEqual(list(result["installed"] or []), [], "a refused admission installs nothing")
        self.assertEqual(list(self.out.iterdir()), [], "nothing is installed")

    def test_the_adversarys_quoted_manifest_path_does_not_earn_the_ownership_token(self) -> None:
        # a9b9404e-A2: take the REAL extractor's stderr for a manifest path that quotes the token (exit 1 there), and hand exactly that exit
        # code and text to the wrapper. Text cannot earn the token; only the dedicated exit code can.
        import contextlib  # noqa: PLC0415
        import io  # noqa: PLC0415

        from tools.repo_hygiene import extract_vendored_native_payload as cli  # noqa: PLC0415

        manifest = json.loads((ROOT / MANIFEST_REL).read_text(encoding="utf-8"))
        for record in manifest["payloads"]:
            if record.get("id") == PAYLOAD_ID:
                record["path"] = f"/{TOKEN_OWNERSHIP}: x.zip"
        (self.base / "spoof-manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            code = cli.main(["--repo-root", str(self.base), "--manifest", str(self.base / "spoof-manifest.json"), "--payload-id", PAYLOAD_ID,
                             "--archive-reference", "x.zip", "--output-dir", str(self.base / "o"), "--record-only"])
        line = err.getvalue().strip().splitlines()[0]
        self.assertTrue(line.startswith("vendored native payload extraction: FAIL: "), line)
        self.assertIn(f"{TOKEN_OWNERSHIP}: ", line, "the quoted token is on the extractor's own FAIL line")
        result = self._exit_with(code, line)
        self.assertFalse(result["ok"], result)
        self.assertEqual(result["refusal"], "", "a quoted token earns no refusal classification")
        self.assertEqual(result["exitCode"], 1)

    def test_only_the_extractors_own_failure_line_earns_the_ownership_token(self) -> None:
        for label, line in {
            "another failure": "vendored native payload extraction: FAIL: platform/qt/FFmpeg/ffmpegWin64.zip must be Git-tracked at exactly this path",
            "the token quoted in passing": f"note: {TOKEN_OWNERSHIP} is a token this tool prints; this line is not a refusal",
            "the token on a line that is not the failure line": f"warning: {TOKEN_OWNERSHIP}: not from the extractor's FAIL line",
        }.items():
            with self.subTest(label):
                result = self._exit_one_with(line)
                self.assertFalse(result["ok"])
                self.assertEqual(result["refusal"], "")
                self.assertEqual(result["exitCode"], 1)


if __name__ == "__main__":
    unittest.main()
