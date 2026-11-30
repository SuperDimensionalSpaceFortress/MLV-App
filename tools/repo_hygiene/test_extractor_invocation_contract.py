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


SPAWN_APIS = frozenset({"run", "Popen", "call", "check_call", "check_output", "getoutput", "getstatusoutput"})


def _spawn_lines(source: str) -> list[int]:
    """Line numbers of every call to a subprocess spawn API, reached as ``subprocess.fn``, through a module alias, or by from-import."""
    tree = ast.parse(source)
    modules: set[str] = set()
    functions: set[str] = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            modules.update((alias.asname or alias.name) for alias in node.names if alias.name == "subprocess")
        elif isinstance(node, ast.ImportFrom) and node.module == "subprocess":
            functions.update((alias.asname or alias.name) for alias in node.names if alias.name in SPAWN_APIS)
    lines = []
    attribute_bases = {id(node.value) for node in ast.walk(tree) if isinstance(node, ast.Attribute)}
    for node in ast.walk(tree):
        # r2, adversary ae420fb4-A3 (the class, not the spelling): the module may only be used as `<module>.<attribute>`. Any other use of its
        # name (`sp = subprocess`, `a = b = subprocess`, `(sp := subprocess)`, `go(subprocess)`, `[subprocess][0]`) hands the module on under
        # a name this guard does not follow, so the bare use is the offender.
        if isinstance(node, ast.Name) and isinstance(node.ctx, ast.Load) and node.id in modules and id(node) not in attribute_bases:
            lines.append(node.lineno)
        # adversary 7a2ddc0d-A4: a spawn API is an offender wherever it is NAMED, not only where it is called, so `spawn = subprocess.run`,
        # `getattr(subprocess, "run")` and `from subprocess import *` cannot hide the call from the guard.
        if isinstance(node, ast.Attribute) and isinstance(node.value, ast.Name) and node.value.id in modules and node.attr in SPAWN_APIS:
            lines.append(node.lineno)
        elif isinstance(node, ast.ImportFrom) and node.module == "subprocess" and any(a.name == "*" or a.name in SPAWN_APIS for a in node.names):
            lines.append(node.lineno)
        elif isinstance(node, ast.Call) and isinstance(node.func, ast.Name):
            if node.func.id in functions:
                lines.append(node.lineno)
            elif node.func.id in {"getattr", "__import__", "eval", "exec"} and node.args:
                first = node.args[0]
                if (isinstance(first, ast.Name) and first.id in modules) or (isinstance(first, ast.Constant) and first.value == "subprocess"):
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


# ONE table of vectors for the safe.directory carry-over (r2, adversary ae420fb4-A2). The Python helper (tools.repo_hygiene.git_env) and the
# PowerShell wrapper (Get-PinnedPayloadGitConfigEnvironment) are both driven by it, so the two parsers cannot drift, and the COUNT rows are
# also run through real git (``LiveGitCountTests``) so the table itself cannot drift from git.
#
# The rule, read from git's own behaviour (strtoul base 10, the whole string must be consumed, more than INT_MAX is refused, and every
# GIT_CONFIG_KEY_i / GIT_CONFIG_VALUE_i below the count must exist): a count git accepts keeps its ``safe.directory`` entries (renumbered
# from 0, nothing else); a count git refuses is handed on UNCHANGED, alone, so the git child dies exactly as git itself does and the
# ownership exception is never silently dropped (and nothing is admitted that git would not admit).
_SAFE0 = {"GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "C:/r"}
_CARRIED_ONE = {"GIT_CONFIG_COUNT": "1", **_SAFE0}

# (GIT_CONFIG_COUNT text, outcome with ONE safe.directory entry at index 0): "one" = git reads 1 entry, "zero" = git reads 0 entries,
# "fatal" = git refuses (``bogus count``, ``too many entries``, or ``missing config key`` for a count the entries do not fill).
COUNT_VECTORS = (
    ("1", "one"), ("+1", "one"), (" 1", "one"), ("\t1", "one"), ("01", "one"), ("0" * 5000 + "1", "one"),
    ("0", "zero"), ("+0", "zero"), ("-0", "zero"), ("", "zero"),
    ("-1", "fatal"), ("+-1", "fatal"), ("1x", "fatal"), ("1 ", "fatal"), (" ", "fatal"), ("+", "fatal"), ("-", "fatal"), ("x", "fatal"),
    ("1.5", "fatal"), ("0x1", "fatal"), ("1k", "fatal"), ("\u0663", "fatal"), ("\uff11", "fatal"),
    ("2", "fatal"), ("2147483647", "fatal"), ("2147483648", "fatal"), ("4294967296", "fatal"), ("9" * 5000, "fatal"),
)


def _expected_child_env(count: str, outcome: str) -> dict:
    if outcome == "one":
        return dict(_CARRIED_ONE)
    if outcome == "fatal":
        return {"GIT_CONFIG_COUNT": count}
    return {}


def _case_table() -> list[tuple[str, dict, dict]]:
    """(label, inherited environment, the GIT_CONFIG_* set the git child must receive)."""
    cases = [(f"count {ascii(count[:12])}.. ({len(count)} chars)", dict(GIT_CONFIG_COUNT=count, **_SAFE0), _expected_child_env(count, outcome))
             for count, outcome in COUNT_VECTORS]
    cases += [
        ("only safe.directory is carried, renumbered",
         {"GIT_CONFIG_COUNT": "3", "GIT_CONFIG_KEY_0": "core.bare", "GIT_CONFIG_VALUE_0": "not-a-bool", "GIT_CONFIG_KEY_1": "Safe.Directory",
          "GIT_CONFIG_VALUE_1": "C:/r", "GIT_CONFIG_KEY_2": "core.worktree", "GIT_CONFIG_VALUE_2": "C:/elsewhere"}, _CARRIED_ONE),
        ("a config with no safe.directory carries nothing",
         {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "core.bare", "GIT_CONFIG_VALUE_0": "not-a-bool"}, {}),
        ("two entries keep their order",
         {"GIT_CONFIG_COUNT": "2", "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "C:/a", "GIT_CONFIG_KEY_1": "Safe.Directory",
          "GIT_CONFIG_VALUE_1": "C:/b/*"},
         {"GIT_CONFIG_COUNT": "2", "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "C:/a", "GIT_CONFIG_KEY_1": "safe.directory",
          "GIT_CONFIG_VALUE_1": "C:/b/*"}),
        ("an entry at or past the count is not an entry",
         {"GIT_CONFIG_COUNT": "1", **_SAFE0, "GIT_CONFIG_KEY_1": "safe.directory", "GIT_CONFIG_VALUE_1": "C:/past"}, _CARRIED_ONE),
        ("a missing value is git's fatal error",
         {"GIT_CONFIG_COUNT": "2", **_SAFE0, "GIT_CONFIG_KEY_1": "safe.directory"}, {"GIT_CONFIG_COUNT": "2"}),
        ("a missing key is git's fatal error", {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_VALUE_0": "C:/r"}, {"GIT_CONFIG_COUNT": "1"}),
        ("entries without a count are not read", dict(_SAFE0), {}),
        ("a look-alike name (dotless i) is not the count", {"G\u0131T_CONFIG_COUNT": "1", **_SAFE0}, {}),
        ("a look-alike name (dotless i) is not a value", {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "safe.directory",
                                                          "G\u0131T_CONFIG_VALUE_0": "C:/r"}, {"GIT_CONFIG_COUNT": "1"}),
        ("a look-alike key text is not safe.directory",
         {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "\u017fafe.directory", "GIT_CONFIG_VALUE_0": "C:/r"}, {}),
    ]
    return cases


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

    # adversary 4703cce6-A1: stripping EVERY GIT_* also stripped GIT_CONFIG_* entries that carry `safe.directory`, so a checkout owned by
    # another account (a sandbox user) read as "dubious ownership" (git exit 128) and an honest tracked archive was refused. Only
    # `safe.directory` triples are carried over (r2: in the child environment, renumbered; r1 passed them as -c arguments, ae420fb4-A1);
    # every other inherited config key stays out.
    def test_only_safe_directory_config_entries_are_carried_over(self) -> None:
        # r2: the entries travel in the child ENVIRONMENT (a renumbered GIT_CONFIG_COUNT / KEY_n / VALUE_n set), never as -c arguments.
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        for label, env, expected in _case_table():
            with self.subTest(label):
                self.assertEqual(git_env.git_config_environment(env), expected)
        self.assertEqual(git_env.git_config_environment({}), {})
        self.assertFalse(hasattr(git_env, "safe_directory_config_args"), "the argv spelling is gone: no argument length depends on the entry count")

    def test_the_entry_count_is_never_a_cap_or_a_crash_and_never_a_command_line(self) -> None:
        # adversary ae420fb4-A1: 1600 entries as `-c` pairs made a 42297-character command line (WinError 206) and a tracked archive was
        # refused. The entries now travel in the environment, so the command line does not grow with the count, and real git reads them all.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        env = {"GIT_CONFIG_COUNT": "1600"}
        for index in range(1600):
            env[f"GIT_CONFIG_KEY_{index}"] = "safe.directory"
            env[f"GIT_CONFIG_VALUE_{index}"] = f"C:/r{index}"
        seen = {}
        real_run = subprocess.run

        def spy(argv, **kwargs):
            seen["argv"] = list(argv)
            return real_run(argv, **kwargs)

        base = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
        with mock.patch.dict(os.environ, dict(base, **env), clear=True), mock.patch.object(git_env.subprocess, "run", spy):
            done = git_env.run_git(ROOT, "config", "--get-all", "safe.directory", text=True)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(done.stdout.splitlines(), [f"C:/r{index}" for index in range(1600)], "real git read every entry, in order")
        self.assertLess(len(subprocess.list2cmdline(seen["argv"])), 300, "the command line does not depend on the entry count")
        self.assertNotIn("-c", seen["argv"])

    def test_run_git_gives_git_a_refused_count_unchanged_so_git_itself_refuses(self) -> None:
        # adversary ae420fb4-A2: a count git refuses was silently dropped (the child then ran as if nothing was wrong) or, for a spelling git
        # accepts, the ownership exception was dropped. Now git decides: accepted spellings keep their entries, refused ones die as in git.
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        base = {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}
        with mock.patch.dict(os.environ, dict(base, GIT_CONFIG_COUNT="1x", **_SAFE0), clear=True):
            refused = git_env.run_git(ROOT, "config", "--get-all", "safe.directory", text=True)
        self.assertEqual(refused.returncode, 128, refused.stdout + refused.stderr)
        self.assertIn("bogus count", refused.stderr)
        with mock.patch.dict(os.environ, dict(base, GIT_CONFIG_COUNT="+1", **_SAFE0), clear=True):
            accepted = git_env.run_git(ROOT, "config", "--get-all", "safe.directory", text=True)
        self.assertEqual((accepted.returncode, accepted.stdout.strip()), (0, "C:/r"), accepted.stderr)

    def test_run_git_passes_the_safe_directory_entries_and_no_other_git_variable(self) -> None:
        from unittest import mock  # noqa: PLC0415

        from tools.repo_hygiene import git_env  # noqa: PLC0415

        env = dict(os.environ, GIT_INDEX_FILE="C:/foreign/index", GIT_DIR="C:/foreign/.git", GIT_CONFIG_COUNT="2",
                   GIT_CONFIG_KEY_0="safe.directory", GIT_CONFIG_VALUE_0="C:/repo", GIT_CONFIG_KEY_1="core.worktree", GIT_CONFIG_VALUE_1="C:/x")
        seen = {}

        def fake_run(argv, **kwargs):
            seen["argv"], seen["env"] = list(argv), kwargs["env"]
            return subprocess.CompletedProcess(argv, 0, b"", b"")

        with mock.patch.dict(os.environ, env, clear=True), mock.patch.object(git_env.subprocess, "run", fake_run):
            git_env.run_git(Path("C:/repo"), "ls-files")
        self.assertEqual(seen["argv"], ["git", "-C", str(Path("C:/repo")), "ls-files"])
        self.assertEqual({k: v for k, v in seen["env"].items() if k.upper().startswith("GIT_")},
                         {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "C:/repo"})


class LiveGitCountTests(unittest.TestCase):
    """The COUNT_VECTORS rows are what real git does, not what this file believes (r2, adversary ae420fb4-A2)."""

    @classmethod
    def setUpClass(cls) -> None:
        if shutil.which("git") is None:
            raise unittest.SkipTest("git is not on PATH")

    @staticmethod
    def _classify(env_extra: dict) -> str:
        done = _git(ROOT, "config", "--get-all", "safe.directory", env=env_extra)
        if done.returncode == 128:
            return "fatal"
        return "one" if done.stdout.strip() == "C:/r" else "zero"

    def test_every_count_vector_is_what_git_does_and_the_carried_set_behaves_the_same(self) -> None:
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        for count, outcome in COUNT_VECTORS:
            with self.subTest(count=count[:12], chars=len(count)):
                env = dict(GIT_CONFIG_COUNT=count, **_SAFE0)
                self.assertEqual(self._classify(env), outcome, "the table drifted from git")
                self.assertEqual(self._classify(git_env.git_config_environment(env)), outcome,
                                 "the carried set must behave as git behaves on the original")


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
        self.assertIn(str(self.extractor), result["reason"], "the refusal names the extractor it refused")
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

    def test_the_wrapper_hands_the_extractor_only_safe_directory_config(self) -> None:
        # adversary 4703cce6-A1 (wrapper sibling :541): the wrapper dropped every GIT_*, GIT_CONFIG_* included, before the CLI could carry
        # safe.directory over. GIT_CONFIG_COUNT/KEY_n/VALUE_n now reach the CLI (which keeps only safe.directory); nothing else does.
        self.extractor.write_text(
            "import os, sys\n"
            "sys.stderr.write('SEEN=' + ','.join(f'{k}={os.environ[k]}' for k in sorted(os.environ) if k.upper().startswith('GIT_')) + ';\\n')\n"
            "sys.exit(3)\n", encoding="utf-8")

        def seen(env_extra: dict) -> str:
            result = self._install(env_extra=env_extra)
            return result["reason"].split("SEEN=", 1)[1].split(";", 1)[0]

        base = {"GIT_INDEX_FILE": "x", "GIT_DIR": "y", "GIT_TRACE": "z", "GIT_CONFIG_GLOBAL": "g"}
        self.assertEqual(seen(dict(base, GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="safe.directory", GIT_CONFIG_VALUE_0="C:/r")),
                         "GIT_CONFIG_COUNT=1,GIT_CONFIG_KEY_0=safe.directory,GIT_CONFIG_VALUE_0=C:/r")
        # adversary 7a2ddc0d-A3: an inherited NON-safe.directory entry (core.bare=not-a-bool makes git exit 128; core.worktree re-aims it) is
        # not restored; the safe.directory entry is renumbered to index 0 so the pair stays contiguous.
        self.assertEqual(
            seen(dict(base, GIT_CONFIG_COUNT="3", GIT_CONFIG_KEY_0="core.bare", GIT_CONFIG_VALUE_0="not-a-bool", GIT_CONFIG_KEY_1="Safe.Directory",
                      GIT_CONFIG_VALUE_1="C:/r", GIT_CONFIG_KEY_2="core.worktree", GIT_CONFIG_VALUE_2="C:/elsewhere")),
            "GIT_CONFIG_COUNT=1,GIT_CONFIG_KEY_0=safe.directory,GIT_CONFIG_VALUE_0=C:/r")
        self.assertEqual(seen(dict(base, GIT_CONFIG_COUNT="1", GIT_CONFIG_KEY_0="core.bare", GIT_CONFIG_VALUE_0="not-a-bool")), "")
        self.assertEqual(seen(dict(base, GIT_CONFIG_COUNT="0" * 5000 + "1", GIT_CONFIG_KEY_0="safe.directory", GIT_CONFIG_VALUE_0="C:/r")),
                         "GIT_CONFIG_COUNT=1,GIT_CONFIG_KEY_0=safe.directory,GIT_CONFIG_VALUE_0=C:/r")
        # r2 (adversary ae420fb4-A2): git accepts a count spelled `+1`, ` 1` or tab-1, so the exception survives; a count git refuses reaches the
        # CLI UNCHANGED (and alone), so its git child dies as git does instead of running without the exception.
        for count in ("+1", " 1", "\t1"):
            self.assertEqual(seen(dict(base, GIT_CONFIG_COUNT=count, **_SAFE0)), "GIT_CONFIG_COUNT=1,GIT_CONFIG_KEY_0=safe.directory,GIT_CONFIG_VALUE_0=C:/r", repr(count))
        self.assertEqual(seen(dict(base, GIT_CONFIG_COUNT="1x", **_SAFE0)), "GIT_CONFIG_COUNT=1x")
        self.assertEqual(seen(dict(base, GIT_CONFIG_COUNT="-1", **_SAFE0)), "GIT_CONFIG_COUNT=-1")

    def test_the_wrapper_parses_the_config_count_by_the_same_table_as_the_python_helper(self) -> None:
        # r2: ONE table (_case_table) drives this and the Python helper test, so the two parsers cannot drift. One pwsh launch for all rows.
        module = str(MODULE).replace("'", "''")
        script = (
            "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)\n"
            f"Import-Module '{module}' -Force\n"
            "$cases = $env:PEC_CASES | ConvertFrom-Json\n"
            "$out = foreach ($case in $cases) {\n"
            "  $table = @{}\n"
            "  foreach ($p in $case.env.PSObject.Properties) { $table[[string]$p.Name] = [string]$p.Value }\n"
            "  $got = & (Get-Module release-runtime-admission) { param($t) Get-PinnedPayloadGitConfigEnvironment -Environment $t } $table\n"
            "  $flat = [ordered]@{}\n"
            "  foreach ($k in @($got.Keys | Sort-Object)) { $flat[[string]$k] = [string]$got[$k] }\n"
            "  [pscustomobject]@{ label = $case.label; got = $flat }\n"
            "}\n"
            "ConvertTo-Json -InputObject @($out) -Depth 5 -Compress\n"
        )
        cases = _case_table()
        payload = json.dumps([{"label": label, "env": env} for label, env, _ in cases])
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], capture_output=True, text=True,
                              timeout=600, env=dict(os.environ, PEC_CASES=payload), encoding="utf-8")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        results = json.loads(proc.stdout)
        self.assertEqual(len(results), len(cases))
        for (label, _env, expected), result in zip(cases, results):
            with self.subTest(label):
                self.assertEqual(result["label"], label)
                self.assertEqual(dict(result["got"]), expected)


if __name__ == "__main__":
    unittest.main()
