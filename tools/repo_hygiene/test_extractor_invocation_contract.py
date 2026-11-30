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

    def test_no_subprocess_call_in_the_extractor_or_its_library_names_git_directly(self) -> None:
        offenders = []
        for path in (EXTRACTOR, PAYLOADS):
            tree = ast.parse(path.read_text(encoding="utf-8"))
            for node in ast.walk(tree):
                if not (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                        and isinstance(node.func.value, ast.Name) and node.func.value.id == "subprocess"):
                    continue
                first = node.args[0] if node.args else None
                if isinstance(first, ast.List) and first.elts and isinstance(first.elts[0], ast.Constant) and first.elts[0].value == "git":
                    offenders.append(f"{path.name}:{node.lineno}")
        self.assertEqual(offenders, [], "start git through tools.repo_hygiene.git_env.run_git so GIT_* never reaches the child")

    def test_the_wrapper_removes_the_same_prefix_the_helper_does(self) -> None:
        from tools.repo_hygiene import git_env  # noqa: PLC0415

        text = MODULE.read_text(encoding="utf-8")
        self.assertIn(f"-like '{git_env.GIT_ENV_PREFIX}*'", text, "the wrapper's GIT_* strip drifted from git_env.GIT_ENV_PREFIX")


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

    def _install(self) -> dict:
        module = str(MODULE).replace("'", "''")
        script = (
            f"Import-Module '{module}' -Force\n"
            f"$r = Install-PinnedVendoredPayload -RepoRoot $env:PEC_REPO -PayloadId '{PAYLOAD_ID}' -ArchiveReference 'ffmpegWin64.zip' "
            "-OutputDir $env:PEC_OUT -TimeoutSec 120\n"
            "$r | Select-Object ok, reason, exitCode, stderr, installed | ConvertTo-Json -Depth 4 -Compress\n"
        )
        env = dict(os.environ, PEC_REPO=str(self.repo), PEC_OUT=str(self.out))
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                              capture_output=True, text=True, timeout=600, env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return json.loads(proc.stdout)

    def test_an_extractor_without_the_new_flags_is_refused_with_the_typed_token_and_its_path(self) -> None:
        result = self._install()
        self.assertFalse(result["ok"], result)
        self.assertIn(TOKEN, result["reason"])
        self.assertIn(str(self.extractor), result["reason"], "the refusal names the extractor it refused")
        self.assertIn("--transaction-id", result["reason"], "the refusal names the cause")
        self.assertEqual(result["exitCode"], 2, "the extractor's own exit code is still reported")
        self.assertEqual(list(result["installed"] or []), [], "an old extractor is never admitted")
        self.assertEqual(list(self.out.iterdir()), [], "nothing is installed")

    def test_a_current_extractor_failing_for_its_own_reason_is_not_called_unsupported(self) -> None:
        # A real, current extractor that refuses the request (wrong archive reference) exits 1 with its own message: no token.
        module = str(MODULE).replace("'", "''")
        script = (
            f"Import-Module '{module}' -Force\n"
            f"$r = Install-PinnedVendoredPayload -RepoRoot $env:PEC_REPO -PayloadId '{PAYLOAD_ID}' -ArchiveReference 'notTheArchive.zip' "
            "-OutputDir $env:PEC_OUT -TimeoutSec 120\n"
            "$r | Select-Object ok, reason, exitCode | ConvertTo-Json -Depth 3 -Compress\n"
        )
        out = self.base / "out2"
        env = dict(os.environ, PEC_REPO=str(ROOT), PEC_OUT=str(out))
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                              capture_output=True, text=True, timeout=600, env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        result = json.loads(proc.stdout)
        self.assertFalse(result["ok"])
        self.assertEqual(result["exitCode"], 1)
        self.assertNotIn(TOKEN, result["reason"])


if __name__ == "__main__":
    unittest.main()
