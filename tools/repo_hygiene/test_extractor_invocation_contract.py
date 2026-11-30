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
    for node in ast.walk(tree):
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
    # `safe.directory` triples are carried over, as -c arguments; every other inherited config key stays out.
    def test_only_safe_directory_config_entries_are_carried_over(self) -> None:
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        env = {
            "GIT_CONFIG_COUNT": "4",
            "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "C:/a",
            "GIT_CONFIG_KEY_1": "core.worktree", "GIT_CONFIG_VALUE_1": "C:/elsewhere",
            "GIT_CONFIG_KEY_2": "Safe.Directory", "GIT_CONFIG_VALUE_2": "C:/b/*",
            "GIT_CONFIG_KEY_3": "include.path", "GIT_CONFIG_VALUE_3": "C:/evil.cfg",
        }
        self.assertEqual(git_env.safe_directory_config_args(env), ["-c", "safe.directory=C:/a", "-c", "safe.directory=C:/b/*"])
        self.assertEqual(git_env.safe_directory_config_args({}), [])
        for bad in ("", "x", "-1", "99999999", "1.5"):
            with self.subTest(count=bad):
                self.assertEqual(git_env.safe_directory_config_args({"GIT_CONFIG_COUNT": bad, "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "v"}),
                                 [] if bad in ("", "x", "-1", "1.5") else ["-c", "safe.directory=v"])
        self.assertEqual(git_env.safe_directory_config_args({"GIT_CONFIG_COUNT": "2", "GIT_CONFIG_KEY_0": "safe.directory"}), [], "a key with no value is skipped")

    def test_the_entry_count_is_never_a_cap_or_a_crash(self) -> None:
        # adversary 7a2ddc0d-A1 / A2: an entry past index 255 was silently dropped, and a count of 5000 zeros then 1 made int() raise
        # ValueError out of the extractor. The entries that EXIST are read, whatever the count's spelling or size.
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        env = {"GIT_CONFIG_COUNT": "257"}
        for index in range(257):
            env[f"GIT_CONFIG_KEY_{index}"] = "safe.directory"
            env[f"GIT_CONFIG_VALUE_{index}"] = f"C:/r{index}"
        args = git_env.safe_directory_config_args(env)
        self.assertEqual(len(args), 2 * 257)
        self.assertEqual(args[-1], "safe.directory=C:/r256", "the last entry survives")
        padded = {"GIT_CONFIG_COUNT": "0" * 5000 + "1", "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "v"}
        self.assertEqual(git_env.safe_directory_config_args(padded), ["-c", "safe.directory=v"])
        huge = {"GIT_CONFIG_COUNT": "9" * 5000, "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "v"}
        self.assertEqual(git_env.safe_directory_config_args(huge), ["-c", "safe.directory=v"])
        self.assertEqual(git_env.safe_directory_config_args({"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_1": "safe.directory", "GIT_CONFIG_VALUE_1": "v"}), [],
                         "an index at or past the count is not an entry")

    def test_run_git_passes_the_safe_directory_entries_and_no_git_variable(self) -> None:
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
        argv = seen["argv"]
        self.assertEqual(argv[:5], ["git", "-c", "safe.directory=C:/repo", "-C", str(Path("C:/repo"))])
        self.assertEqual(argv[5:], ["ls-files"])
        self.assertEqual([k for k in seen["env"] if k.upper().startswith("GIT_")], [])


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


if __name__ == "__main__":
    unittest.main()
