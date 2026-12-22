"""VENUE-REFERENCE-FRAME-JOB-1 -- a tracked venue job runs capture-reference-frame.ps1 under the gate profile.

OUTPUT-BUDGET-KNOWN-GOOD-PROPOSAL-1 (design NO_GO, 2026-10-19) found that no tracked venue job runs
tools/profiling/capture-reference-frame.ps1 and that its argv does not match the wb_locked gate profile (start frame 0 where
the gate compares frame 120, no Look Assist or processing flags). This file pins the fix, with fixtures only (no venue, no
staging, no app launch, no capture):

  1. the generator (tools/profiling/bachelor/reference-frame-runner-job.ps1) bakes EVERY dependency of the capture script as a
     hash-pinned bundle, the way attr3-stage-smoke-runner-job.ps1 does, and the emitted job re-verifies it;
  2. it refuses, with a typed code and BEFORE it writes a job, a clip that Get-DvClipAdmission does not admit;
  3. the gate profile (Look Assist off, processing mode, quality mode, start frame) is read from the committed
     tools/gates/output-budget.json and reaches the capture command line in the job;
  4. capture-reference-frame.ps1's new arguments default to today's argv byte for byte, they reach the app's argv when given,
     and its receipt check (source_advanced, run nonce, exit 43) still refuses under them;
  5. r4 (CoS 81b6c553): a gate profile that needs a committed receipt is refused (generator and emitted job), the job id is the effective
     configuration, a failure between the neutral view and the capture still closes the workspace, and exit 225 stamps the candidate invalid.
"""

from __future__ import annotations

import base64
import concurrent.futures
import hashlib
import io
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import types
import unittest
import unittest.mock
import zipfile
from pathlib import Path

from tools.repo_hygiene import test_playback_launcher_receipt_oracle as oracle_tests
from tools.repo_hygiene.synthetic_mlv import MLV_EXTENSION, write_synthetic_mlv
from tools.repo_hygiene.test_playback_clip_length_gate import PWSH, ROOT, _q, requires_pwsh

GENERATOR = ROOT / "tools" / "profiling" / "bachelor" / "reference-frame-runner-job.ps1"
CAPTURE = oracle_tests.CAPTURE
EXIT_INVALID = oracle_tests.EXIT_INVALID
REFUSED_EXIT = 21
CLOSURE = ("tools/profiling/capture-reference-frame.ps1", "tools/profiling/gui-smoke-length-gate.ps1")
CLIP_ID = "M16-1243"
MANIFEST_SHA = "ab" * 32
CONSENT_SCHEMA = "mlv-app/dual-venue-clip-consent/v1"
requires_windows = unittest.skipUnless(os.name == "nt", "a Windows venue tool: drive-letter agent roots, Win32 file identity in the job's owned-root helpers")


def _git(*args: str, cwd: Path = ROOT) -> bytes:
    return subprocess.run(["git", "-C", str(cwd), *args], capture_output=True, check=True).stdout


def _run(command: list[str], timeout: int = 300, env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(command, capture_output=True, text=True, timeout=timeout, env=env)


_canonical_module: dict[str, object] = {}


def _generator_python() -> list[str]:
    """The interpreter the generator picks (Resolve-ReferenceFramePython): python.exe on PATH when it is Python 3, else the py launcher with -3."""
    python = shutil.which("python.exe")
    if python is not None:
        probe = subprocess.run([python, "-c", "import sys; print(sys.version_info[0])"], capture_output=True, text=True)
        if probe.returncode == 0 and probe.stdout.strip() == "3":
            return [python]
    return ["py", "-3"]


def _canonical_output_budget():
    """tools/gates/output_budget.py compiled from that exact file's current source (adversary pass-10 A3 and pass-11 A1 siblings): `from tools.gates import
    output_budget` would take a sibling tools/gates/output_budget/ package over the file, and any import loader runs a __pycache__ .pyc whose recorded
    source size and mtime match, as the generator's validator load did."""
    if "module" not in _canonical_module:
        path = ROOT / "tools" / "gates" / "output_budget.py"
        module = types.ModuleType("refframe_canonical_output_budget")
        module.__file__ = str(path)
        sys.modules[module.__name__] = module
        exec(compile(path.read_bytes(), str(path), "exec", dont_inherit=True), module.__dict__)
        _canonical_module["module"] = module
    return _canonical_module["module"]


_fixture_repo: dict[str, object] = {}


def _shared_fixture_repo(head: str) -> Path:
    """One read-only clone of this repository at HEAD for the whole module: the generator only reads it (the blanket case asserts it stays clean),
    and every case that needs a repository it may change makes a clone of its own. Removed by tearDownModule."""
    if "repo" not in _fixture_repo:
        holder = tempfile.TemporaryDirectory(prefix="refframe-repo-")
        _fixture_repo["holder"] = holder
        repo = Path(os.path.realpath(holder.name)) / "repo"
        _GeneratorCase.clone_fixture_repo(repo, head)
        _fixture_repo["repo"] = repo
    return _fixture_repo["repo"]  # type: ignore[return-value]


class _GeneratorCase(unittest.TestCase):
    """A shared clone of this repository at HEAD (the committed consent, venue table and gate spec) and a way to run the generator on it."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="refframe-gen-")
        cls.tmp = Path(os.path.realpath(cls._tmp.name))
        cls.head = _git("rev-parse", "HEAD").decode().strip()
        cls.repo = _shared_fixture_repo(cls.head)
        cls._default_emission: str | None = None
        cls._emission_by_inputs: dict[tuple[str, str], str] = {}

    @staticmethod
    def clone_fixture_repo(repo: Path, head: str) -> None:
        subprocess.run(["git", "clone", "-q", "--shared", "--no-checkout", str(ROOT), str(repo)], check=True)
        subprocess.run(["git", "-C", str(repo), "sparse-checkout", "set", "--cone", "tools"], check=True)
        subprocess.run(["git", "-C", str(repo), "checkout", "-q", head], check=True)
        # the clip resolver reads the spec from the full ref refs/remotes/fork/master, never the working tree
        subprocess.run(["git", "-C", str(repo), "update-ref", "refs/remotes/fork/master", head], check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def generate(self, name: str, *extra: str, clip_id: str = CLIP_ID) -> tuple[subprocess.CompletedProcess, Path]:
        out = self.tmp / f"{name}.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", clip_id,
                     "-RepoRoot", str(self.repo), "-OutFile", str(out), *extra])
        return proc, out

    def emitted(self, name: str = "fix", *, fresh: bool = False) -> str:
        """The job text for the default inputs. The generator is a pure function of its pinned inputs (the identity test asserts a second run
        is byte-identical in id), so the tests that only read the text share one pwsh launch per class; `fresh` forces a launch of its own."""
        if not fresh and self._default_emission is not None:
            return self._default_emission
        proc, out = self.generate(name)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
        text = out.read_text(encoding="utf-8")
        if not fresh:
            type(self)._default_emission = text
        return text

    def emitted_file(self, name: str) -> Path:
        """The default emission written to a file of this test's own, for a test that runs or mutates the job."""
        out = self.tmp / f"{name}.job.ps1"
        out.write_text(self.emitted(), encoding="utf-8")
        return out

    @staticmethod
    def bundle(job: str) -> dict[str, tuple[str, str]]:
        return {m.group(1): (m.group(2), m.group(3))
                for m in re.finditer(r"name = '([^']+)'; sha256 = '([0-9a-f]{64})'; base64 = '([A-Za-z0-9+/=]+)'", job)}

@requires_pwsh
@requires_windows
class GeneratorTests(_GeneratorCase):
    """The generator, executed. Windows only: it is a Windows venue tool (Join-Path '..\\dual-venue', drive-letter agent roots)."""

    # --- 1. the bundle is hash-pinned ------------------------------------------------------------------------------------------------------------
    def test_the_generated_job_pins_every_dependency_of_the_capture_script_by_committed_hash(self) -> None:
        job = self.emitted()
        pinned = self.bundle(job)
        self.assertEqual(sorted(pinned), sorted(Path(rel).name for rel in CLOSURE))
        for rel in CLOSURE:
            committed = _git("show", f"{self.head}:{rel}")
            sha, payload = pinned[Path(rel).name]
            self.assertEqual(sha, hashlib.sha256(committed).hexdigest(), f"{rel}: the pin is not the committed bytes' sha256")
            self.assertEqual(base64.b64decode(payload), committed, f"{rel}: the embedded bytes are not the committed bytes")

    def test_the_capture_scripts_own_load_sites_are_all_inside_the_pinned_bundle(self) -> None:
        # every sibling capture-reference-frame.ps1 dot-sources must be a bundle member, or the job dies at its own first load line
        text = _git("show", f"{self.head}:{CLOSURE[0]}").decode("utf-8")
        loaded = set(re.findall(r"Join-Path \$PSScriptRoot '([^']+)'", text))
        self.assertTrue(loaded, "the capture script no longer loads a sibling: this assertion is stale")
        self.assertLessEqual(loaded, {Path(rel).name for rel in CLOSURE})

    def test_the_job_pins_the_build_the_commit_the_clip_and_the_gate_profile(self) -> None:
        job = self.emitted()
        self.assertIn(f"$SourceCommit = '{self.head}'", job)
        self.assertIn(f"$ToolsCommit = '{self.head}'", job)
        self.assertIn(f"$BuildManifestSha256 = '{MANIFEST_SHA}'", job)
        self.assertIn(f"$ClipId = '{CLIP_ID}'", job)
        self.assertIn("$GateProfileId = 'wb_locked'", job)

    def test_the_build_commit_and_the_tooling_commit_are_two_different_pins(self) -> None:
        # OUTPUT-BUDGET-KNOWN-GOOD-PROPOSAL-2 stages an OLD build (caf2c612) but needs today's capture script: the bundle comes from the tooling commit.
        old_build = "caf2c612f38bfd21d396ddf04ff65f3b2fdcd5c3"
        out = self.tmp / "twocommits.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", old_build, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(out)])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        job = out.read_text(encoding="utf-8")
        self.assertIn(f"$SourceCommit = '{old_build}'", job)
        self.assertIn(f"$ToolsCommit = '{self.head}'", job)
        self.assertIn(f"MLVApp-playback-attr-3-cuda-{old_build[:12]}.exe", job, "the staged build's cache names come from the build commit")
        for rel in CLOSURE:
            self.assertEqual(self.bundle(job)[Path(rel).name][0], hashlib.sha256(_git("show", f"{self.head}:{rel}")).hexdigest())

    def test_a_tooling_commit_whose_capture_script_predates_the_gate_profile_is_refused(self) -> None:
        # a throwaway clone with one extra commit that removes -StartFrame from the capture script: the job would die at parameter binding on a venue
        clone = self.tmp / "predates-repo"
        self.clone_fixture_repo(clone, self.head)
        script = clone / "tools" / "profiling" / "capture-reference-frame.ps1"
        text = script.read_bytes().decode("utf-8")
        mutated = text.replace("[ValidateRange(0, 2147483647)][int]$StartFrame = 0,", "")
        self.assertNotEqual(mutated, text, "mutation anchor vanished")
        script.write_bytes(mutated.encode("utf-8"))
        subprocess.run(["git", "-C", str(clone), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-a", "-m", "predate"], check=True)
        old_tools = _git("rev-parse", "HEAD", cwd=clone).decode().strip()
        out = self.tmp / "predates.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-ToolsCommit", old_tools, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID,
                     "-RepoRoot", str(clone), "-OutFile", str(out)])
        self.refused(proc, "REFERENCE_FRAME_CAPTURE_SCRIPT_PREDATES_GATE_PROFILE")
        self.assertFalse(out.exists())

    def test_a_tooling_commit_whose_capture_script_has_no_extra_env_is_refused(self) -> None:
        # adversary A3 on fb67a3b2: every job now hands the capture -ExtraEnv (an 'off' job sets the recon switches off), so a capture script without the
        # parameter would fail binding on a venue (exit 70). Refused at generation time, typed, with no job written.
        clone = self.tmp / "noextraenv-repo"
        self.clone_fixture_repo(clone, self.head)
        script = clone / "tools" / "profiling" / "capture-reference-frame.ps1"
        text = script.read_bytes().decode("utf-8")
        mutated = text.replace("[hashtable]$ExtraEnv = @{}", "[hashtable]$CaptureEnvironment = @{}").replace("$ExtraEnv", "$CaptureEnvironment")
        self.assertNotEqual(mutated, text, "mutation anchor vanished")
        script.write_bytes(mutated.encode("utf-8"))
        subprocess.run(["git", "-C", str(clone), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-a", "-m", "rename"], check=True)
        out = self.tmp / "noextraenv.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(clone), "-OutFile", str(out)])
        self.refused(proc, "REFERENCE_FRAME_CAPTURE_SCRIPT_PREDATES_GATE_PROFILE")
        self.assertFalse(out.exists())

    def test_a_gate_field_in_a_json_type_the_canonical_validator_refuses_is_refused_not_coerced(self) -> None:
        # adversary A2 on fb67a3b2: a [string] cast turned ["subset"] into 'subset' and null / [] / {} / an absent key into ''. Each field is read in its JSON type.
        clone = self.tmp / "jsontype-repo"
        self.clone_fixture_repo(clone, self.head)
        spec_path = clone / "tools" / "gates" / "output-budget.json"
        pristine = spec_path.read_text(encoding="utf-8")
        absent = object()
        cases = (("processing-array", "profile", "playbackProcessing", ["subset"], "REFERENCE_FRAME_GATE_PROCESSING_INVALID"),
                 ("processing-null", "profile", "playbackProcessing", None, "REFERENCE_FRAME_GATE_PROCESSING_INVALID"),
                 ("processing-absent", "profile", "playbackProcessing", absent, "REFERENCE_FRAME_GATE_PROCESSING_INVALID"),
                 ("quality-array", "profile", "qualityMode", ["1"], "REFERENCE_FRAME_GATE_QUALITY_MODE_INVALID"),
                 ("quality-newline", "profile", "qualityMode", "1\n", "REFERENCE_FRAME_GATE_QUALITY_MODE_INVALID"),
                 ("startframe-string", "clip", "startFrame", "120", "REFERENCE_FRAME_GATE_START_FRAME_INVALID"))
        for label, where, key, value, code in cases:
            with self.subTest(label=label):
                spec = json.loads(pristine)
                target = next(p for p in spec["profiles"] if p["id"] == "wb_locked") if where == "profile" else next(c for c in spec["clips"] if c["id"] == CLIP_ID)
                if value is absent:
                    del target[key]
                else:
                    target[key] = value
                spec_path.write_text(json.dumps(spec, indent=2) + "\n", encoding="utf-8")
                subprocess.run(["git", "-C", str(clone), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-a", "-m", label], check=True)
                out = self.tmp / f"jsontype-{label}.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(clone), "-OutFile", str(out)])
                self.refused(proc, code)
                self.assertFalse(out.exists())

    def _generate_at_committed_tools(self, clone: Path, rel: str, data: bytes, label: str, extra: tuple[str, ...] = ()) -> tuple[subprocess.CompletedProcess, Path]:
        """Commit `data` as `rel` in `clone` and run the generator with that commit as the tooling commit (the clone's HEAD), plus `extra` arguments."""
        (clone / rel).write_bytes(data)
        subprocess.run(["git", "-C", str(clone), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "--allow-empty", "-a", "-m", label], check=True)
        out = self.tmp / f"{label}.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(clone), "-OutFile", str(out), *extra])
        return proc, out

    def test_a_tooling_capture_script_that_names_extra_env_only_in_a_comment_is_refused(self) -> None:
        # adversary A1 on 70af5ced, its own input: the parameter is renamed and the old declaration survives only as a comment. A regex over the raw
        # text matched the comment, so the job was emitted and its -ExtraEnv would not bind on a venue. The check reads the script's real param block.
        clone = self.tmp / "commentextraenv-repo"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/profiling/capture-reference-frame.ps1"
        text = (clone / rel).read_bytes().decode("utf-8")
        mutated = text.replace("[hashtable]$ExtraEnv = @{}", "[hashtable]$CaptureEnvironment = @{}").replace("$ExtraEnv", "$CaptureEnvironment")
        mutated = mutated.replace("[CmdletBinding()]", "# Former parameter: [hashtable]$ExtraEnv\n[CmdletBinding()]", 1)
        self.assertNotEqual(mutated, text, "mutation anchor vanished")
        self.assertIn("[hashtable]$ExtraEnv", mutated, "the comment must carry the old declaration's text")
        proc, out = self._generate_at_committed_tools(clone, rel, mutated.encode("utf-8"), "commentextraenv")
        self.refused(proc, "REFERENCE_FRAME_CAPTURE_SCRIPT_PREDATES_GATE_PROFILE")
        self.assertFalse(out.exists())

    def test_a_tooling_commit_whose_gate_script_lacks_the_guard_the_job_calls_is_refused(self) -> None:
        # r15, adversary r14 pass A3 on ec0bd66e, its own input and its class: the job dot-sources the bundle's gui-smoke-length-gate.ps1 and calls
        # Test-GuiSmokeParentEnvironment -Environment <the scrubbed names> in its own process. A tooling commit that renamed the guard (its declaration and the
        # capture's two calls) was admitted, and the job failed at captureSetup (227) on a venue, losing the capture's own acceptance or exit 44. Every form
        # the job's call cannot bind to is refused at generation, typed, with no job written; the controls (an untyped -Environment, another parameter
        # explicitly not mandatory) are still admitted.
        clone = self.tmp / "parentguard-repo"
        self.clone_fixture_repo(clone, self.head)
        gate_rel, capture_rel = "tools/profiling/gui-smoke-length-gate.ps1", "tools/profiling/capture-reference-frame.ps1"
        gate_text = (clone / gate_rel).read_bytes().decode("utf-8")
        capture_text = (clone / capture_rel).read_bytes().decode("utf-8")
        declaration = "    param([hashtable]$Environment = $null)\n"
        self.assertEqual(gate_text.count(declaration.replace("\n", "\r\n")) + gate_text.count(declaration), 1, "guard declaration anchor vanished")
        newline = "\r\n" if declaration.replace("\n", "\r\n") in gate_text else "\n"
        anchor = declaration.replace("\n", newline)

        def with_param(replacement: str) -> str:
            return gate_text.replace(anchor, "    param(" + replacement + ")" + newline)
        renamed = "Test-CaptureParentEnvironment"
        cases = (("adversary-renamed", gate_text.replace("Test-GuiSmokeParentEnvironment", renamed), capture_text.replace("Test-GuiSmokeParentEnvironment", renamed), True),
                 ("parameter-renamed", with_param("[hashtable]$Table = $null"), capture_text.replace("-Environment $ExtraEnv", "-Table $ExtraEnv"), True),
                 ("parameter-wrong-type", with_param("[string[]]$Environment = $null"), capture_text, True),
                 ("other-parameter-mandatory", with_param("[hashtable]$Environment = $null, [Parameter(Mandatory)][string]$Venue"), capture_text, True),
                 ("other-parameter-mandatory-true", with_param("[hashtable]$Environment = $null, [Parameter(Mandatory = $true)][string]$Venue"), capture_text, True),
                 ("nested-only", gate_text.replace("function Test-GuiSmokeParentEnvironment {", "if ($false) { function Test-GuiSmokeParentEnvironment {", 1)
                  .replace("function Get-GuiSmokeRefusalReason {", "}" + newline + "function Get-GuiSmokeRefusalReason {", 1), capture_text, True),
                 # r15, adversary r15 pass A1 on eabe7234, its own input and its class: -Environment is judged by the capture's parameter rules, so a
                 # validation attribute on it (which refused the job's one-entry table at binding, 227), no type, or another parameter carrying any
                 # [Parameter()] or a default that is code are refused too
                 ("a1-validate-script", with_param("[ValidateScript({ $_.Count -ge 2 })][hashtable]$Environment = $null"), capture_text, True),
                 ("a1-validate-not-null-or-empty", with_param("[ValidateNotNullOrEmpty()][hashtable]$Environment = $null"), capture_text, True),
                 ("a1-untyped", with_param("$Environment = $null"), capture_text, True),
                 ("a1-other-parameter-attribute", with_param("[hashtable]$Environment = $null, [Parameter(Mandatory = $false)][string]$Venue = ''"), capture_text, True),
                 ("a1-other-parameter-code-default", with_param("[hashtable]$Environment = $null, [string]$Venue = (Get-Date)"), capture_text, True),
                 # r15, adversary r15 pass A2 on 600d8ea2: the job also makes the capture's no-argument call, so a mandatory -Environment is refused
                 ("a2-600d8ea2-mandatory-environment", with_param("[Parameter(Mandatory)][hashtable]$Environment"), capture_text, True),
                 ("control-environment-explicitly-optional", with_param("[Parameter(Mandatory = $false)][hashtable]$Environment = $null"), capture_text, False),
                 # r15, adversary r15 pass A4 on 600d8ea2, its own inputs: a scope prefix still names the command the job calls
                 ("a4-600d8ea2-second-local-declaration", gate_text + newline + "function local:Test-GuiSmokeParentEnvironment { param([ValidateSet('fixture')][string]$Environment) "
                  "[pscustomobject]@{ verdict = 'OK'; message = 'OK' } }" + newline, capture_text, True),
                 ("control-a4-600d8ea2-script-qualified-only", gate_text.replace("function Test-GuiSmokeParentEnvironment {", "function script:Test-GuiSmokeParentEnvironment {", 1),
                  capture_text, False),
                 ("control-other-parameter-optional", with_param("[hashtable]$Environment = $null, [ValidateSet('a', 'b')][string]$Venue = 'a'"), capture_text, False),
                 # r15, adversary r15 pass A4 on eabe7234, its own input: an 'on' job never calls the guard, so its tooling is not held to it
                 ("a4-on-job-renamed", gate_text.replace("Test-GuiSmokeParentEnvironment", renamed), capture_text.replace("Test-GuiSmokeParentEnvironment", renamed), False))
        for label, gate, capture, refused in cases:
            with self.subTest(label=label):
                self.assertNotEqual((gate, capture), (gate_text, capture_text), f"{label}: mutation anchor vanished")
                (clone / capture_rel).write_bytes(capture.encode("utf-8"))
                extra = ("-GpuPlaybackRecon", "on") if label.startswith("a4-on-job") else ()
                proc, out = self._generate_at_committed_tools(clone, gate_rel, gate.encode("utf-8"), f"parentguard-{label}", extra=extra)
                if refused:
                    self.refused(proc, "REFERENCE_FRAME_GATE_SCRIPT_PREDATES_PARENT_ENVIRONMENT_GUARD")
                    self.assertFalse(out.exists())
                else:
                    self.assertEqual(proc.returncode, 0, f"{label}: a guard the job's call binds to was refused: " + proc.stdout + proc.stderr)
                    self.assertTrue(out.exists())

    def test_a_gate_script_whose_load_or_no_argument_guard_call_fails_is_refused(self) -> None:
        # r16, adversary r15 pass A1 and A2 on 0387711e, their own inputs: an off job dot-sources the bundle's gui-smoke-length-gate.ps1 and calls the guard
        # with no argument and then with -Environment. A1: an -Environment default that does not convert to [hashtable] ('not-a-table') passed generation
        # and failed the no-argument call (227 on the venue). A2: a script-level param block with a bad default, or a #Requires line, passed (only the
        # function's own parameters were judged) and the dot-source threw (227). Both are refused at generation, typed, with no job written; the
        # differential CaptureScriptParameterCheckTests.test_the_guard_check_never_admits_a_gate_script_the_jobs_load_and_two_calls_refuse covers the class.
        clone = self.tmp / "parentguard-load-repo"
        self.clone_fixture_repo(clone, self.head)
        gate_rel = "tools/profiling/gui-smoke-length-gate.ps1"
        gate_text = (clone / gate_rel).read_bytes().decode("utf-8")
        declaration = "    param([hashtable]$Environment = $null)\n"
        newline = "\r\n" if declaration.replace("\n", "\r\n") in gate_text else "\n"
        anchor = declaration.replace("\n", newline)
        self.assertEqual(gate_text.count(anchor), 1, "guard declaration anchor vanished")

        def with_param(replacement: str) -> str:
            return gate_text.replace(anchor, "    param(" + replacement + ")" + newline)
        cases = (("a1-0387711e-environment-default-not-a-table", with_param("[hashtable]$Environment = 'not-a-table'"), True),
                 ("a1-environment-default-number", with_param("[hashtable]$Environment = 5"), True),
                 ("a1-environment-default-code", with_param("[hashtable]$Environment = (Get-Date)"), True),
                 ("control-a1-environment-no-default", with_param("[hashtable]$Environment"), False),
                 ("control-a1-environment-empty-table-default", with_param("[hashtable]$Environment = @{}"), False),
                 ("a2-0387711e-script-param-bad-default", "param([int]$GateLoadBudget = 'not-an-int')" + newline + gate_text, True),
                 ("a2-0387711e-requires-version", "#Requires -Version 99.0" + newline + gate_text, True),
                 ("a2-using-namespace", "using namespace System.Text" + newline + gate_text, True),
                 ("a2-class", gate_text + newline + "class GateHelper { [int]$Value }" + newline, True),
                 ("control-a2-leading-comment", "# a leading comment, no directive" + newline + gate_text, False),
                 # r16, adversary r16 pass A1 on 49b39df0, its own input: a top-level return before the guard is declared
                 ("a1-49b39df0-top-level-return", "return" + newline + gate_text, True))
        for label, gate, refused in cases:
            with self.subTest(label=label):
                self.assertNotEqual(gate, gate_text, f"{label}: mutation anchor vanished")
                proc, out = self._generate_at_committed_tools(clone, gate_rel, gate.encode("utf-8"), f"parentguard-load-{label}", extra=("-GpuPlaybackRecon", "off"))
                if refused:
                    self.refused(proc, "REFERENCE_FRAME_GATE_SCRIPT_PREDATES_PARENT_ENVIRONMENT_GUARD")
                    self.assertFalse(out.exists())
                else:
                    self.assertEqual(proc.returncode, 0, f"{label}: a gate script the job loads and calls was refused: " + proc.stdout + proc.stderr)
                    self.assertTrue(out.exists())

    def test_a_gate_script_that_writes_a_name_the_capture_has_bound_is_refused(self) -> None:
        # r18, adversary r17 pass A2 on 204ef128, its own inputs and its class: the gate load check admitted a top-level write of a name a fresh runspace
        # does not know, but the capture dot-sources the gate into a scope where its own parameters ([int]$Seconds, [int]$SettleMs, [int]$PresentedFrames,
        # [ValidateRange(0, ...)][int]$StartFrame) and its pre-gate variables are already bound, so `$Seconds = 'abc'` loads in a fresh runspace and throws
        # in the capture. Every name the bundled capture has bound before its dot-source is now a known name, so the write is refused at generation, typed.
        # Controls: a fresh name, and the committed gate, are still admitted.
        clone = self.tmp / "parentguard-capture-names-repo"
        self.clone_fixture_repo(clone, self.head)
        gate_rel = "tools/profiling/gui-smoke-length-gate.ps1"
        gate_text = (clone / gate_rel).read_bytes().decode("utf-8")
        newline = "\r\n" if "\r\n" in gate_text else "\n"
        cases = (("a2-204ef128-seconds-string", "$Seconds = 'abc'", True),
                 ("a2-204ef128-settle-ms-string", "$SettleMs = 'abc'", True),
                 ("a2-204ef128-presented-frames-string", "$PresentedFrames = 'abc'", True),
                 ("a2-204ef128-start-frame-out-of-range", "$StartFrame = -1", True),
                 ("sibling-script-qualified-parameter", "$script:Seconds = 30", True),
                 ("sibling-extra-env-table", "$ExtraEnv = 'not-a-table'", True),
                 ("sibling-pre-gate-variable-applied", "$applied = 'x'", True),
                 ("sibling-pre-gate-variable-hub-hosts", "$hubHostsNoLocalPlayback = 'x'", True),
                 ("control-a-fresh-name", "$GuiSmokeFixtureNote = 'abc'", False))
        for label, line, refused in cases:
            with self.subTest(label=label):
                proc, out = self._generate_at_committed_tools(clone, gate_rel, (line + newline + gate_text).encode("utf-8"), f"parentguard-capnames-{label}",
                                                              extra=("-GpuPlaybackRecon", "off"))
                if refused:
                    self.refused(proc, "REFERENCE_FRAME_GATE_SCRIPT_PREDATES_PARENT_ENVIRONMENT_GUARD")
                    self.assertFalse(out.exists())
                else:
                    self.assertEqual(proc.returncode, 0, f"{label}: a gate write of a name the capture never binds was refused: " + proc.stdout + proc.stderr)
                    self.assertTrue(out.exists())

    def test_a_gate_write_of_a_name_the_capture_binds_anywhere_or_by_name_is_refused(self) -> None:
        # r18, adversary r18 pass A3 on 9bf0733a, its own inputs and its class: the bound-name scan read only the capture's top-level statements before the
        # first one that dot-sources, so a binding nested in a block (`if ($true) { [int]$CapturePreviewCount = 1; . <gate> }`) or made by name
        # (New-Variable -Name CaptureSequence -Option ReadOnly) was missed, and the gate's write of it was admitted and threw at load. Every variable the
        # capture names anywhere, and every identifier it spells as a string or bareword, now counts as bound. Control: a fresh name is admitted.
        clone = self.tmp / "parentguard-capture-anywhere-repo"
        self.clone_fixture_repo(clone, self.head)
        gate_rel, capture_rel = "tools/profiling/gui-smoke-length-gate.ps1", "tools/profiling/capture-reference-frame.ps1"
        gate_text = (clone / gate_rel).read_bytes().decode("utf-8")
        capture_text = (clone / capture_rel).read_bytes().decode("utf-8")
        newline = "\r\n" if "\r\n" in gate_text else "\n"
        load = ". (Join-Path $PSScriptRoot 'gui-smoke-length-gate.ps1')"
        self.assertEqual(capture_text.count(load), 1, "capture gate-load anchor vanished")
        cases = (("a3-9bf0733a-typed-binding-in-a-block", capture_text.replace(load, "if ($true) { [int]$CapturePreviewCount = 1; " + load + " }"),
                  "$CapturePreviewCount = 'preview'", True),
                 ("a3-9bf0733a-new-variable-read-only", capture_text.replace(load, "New-Variable -Name CaptureSequence -Option ReadOnly -Value 0; " + load),
                  "$CaptureSequence = 1", True),
                 ("sibling-set-variable-bareword", capture_text.replace(load, "Set-Variable -Name CaptureStage -Value 0 -Option Constant; " + load),
                  "$CaptureStage = 1", True),
                 ("control-a-fresh-name", capture_text.replace(load, "if ($true) { [int]$CapturePreviewCount = 1; " + load + " }"), "$GuiSmokeFixtureNote = 'x'", False))
        for label, capture, gate_line, refused in cases:
            with self.subTest(label=label):
                self.assertNotEqual(capture, capture_text, f"{label}: mutation anchor vanished")
                (clone / capture_rel).write_bytes(capture.encode("utf-8"))
                proc, out = self._generate_at_committed_tools(clone, gate_rel, (gate_line + newline + gate_text).encode("utf-8"), f"parentguard-anywhere-{label}",
                                                              extra=("-GpuPlaybackRecon", "off"))
                if refused:
                    self.refused(proc, "REFERENCE_FRAME_GATE_SCRIPT_PREDATES_PARENT_ENVIRONMENT_GUARD")
                    self.assertFalse(out.exists())
                else:
                    self.assertEqual(proc.returncode, 0, f"{label}: a gate write of a name the capture never binds was refused: " + proc.stdout + proc.stderr)
                    self.assertTrue(out.exists())
        (clone / capture_rel).write_bytes(capture_text.encode("utf-8"))

    def test_a_capture_script_whose_guard_the_off_job_cannot_judge_in_place_is_refused(self) -> None:
        # r18 (adversary r17 pass A1 on 204ef128 and the d03cff86-A1 residual): an off job judges the scrubbed names by running the bundled capture script
        # itself, with the job's own arguments, up to the first top-level statement after the one that calls its guard (a line breakpoint the generator
        # bakes from the capture's AST), so the guard sees the capture's own scope and environment. A capture that has no such statement, or whose guard
        # calls are not all in one top-level statement, or whose next statement shares the guard statement's last line, cannot be stopped there, and is
        # refused at generation, typed, with no job written. Controls: the committed capture, and the guard loop wrapped in a block, are admitted.
        clone = self.tmp / "capture-judge-line-repo"
        self.clone_fixture_repo(clone, self.head)
        gate_rel, capture_rel = "tools/profiling/gui-smoke-length-gate.ps1", "tools/profiling/capture-reference-frame.ps1"
        gate_bytes = (clone / gate_rel).read_bytes()
        capture_text = (clone / capture_rel).read_bytes().decode("utf-8")
        newline = "\r\n" if "\r\n" in capture_text else "\n"
        loop_head = "foreach ($envGate in @((Test-GuiSmokeParentEnvironment), (Test-GuiSmokeParentEnvironment -Environment $ExtraEnv))) {"
        after = "$capturedLength = Get-GuiSmokeClipLength -Path $Clip"
        self.assertEqual(capture_text.count(loop_head), 1, "capture guard loop anchor vanished")
        self.assertEqual(capture_text.count(newline + after), 1, "capture post-guard anchor vanished")
        loop_start = capture_text.index(loop_head)
        loop_end = capture_text.index(newline + after)
        loop_text = capture_text[loop_start:loop_end]
        cases = (("same-line-as-the-guard-loop", capture_text.replace(newline + after, "; " + after), True),
                 ("guard-calls-split-over-two-statements", capture_text.replace(loop_text, loop_text + newline + "$null = Test-GuiSmokeParentEnvironment"), True),
                 ("guard-call-inside-a-capture-function", capture_text.replace(loop_text, loop_text + newline +
                  "function Test-CaptureAgain { Test-GuiSmokeParentEnvironment }"), True),
                 ("next-statement-a-function-definition", capture_text.replace(newline + after, newline + "function Get-CaptureNothing { }" + newline + after), True),
                 # r19: the guard statement's own lines hold the breakpoint that hands the guard the inherited values, so no earlier statement may share them
                 ("previous-statement-on-the-guard-line", capture_text.replace(loop_head, "$null = 1; " + loop_head), True),
                 ("control-guard-loop-in-a-block", capture_text.replace(loop_text, "if ($true) {" + newline + loop_text + newline + "}"), False),
                 ("control-committed", capture_text, False))
        for label, capture, refused in cases:
            with self.subTest(label=label):
                if label != "control-committed":
                    self.assertNotEqual(capture, capture_text, f"{label}: mutation anchor vanished")
                (clone / capture_rel).write_bytes(capture.encode("utf-8"))
                proc, out = self._generate_at_committed_tools(clone, gate_rel, gate_bytes, f"capture-judge-line-{label}", extra=("-GpuPlaybackRecon", "off"))
                if refused:
                    self.refused(proc, "REFERENCE_FRAME_CAPTURE_SCRIPT_GUARD_NOT_JUDGEABLE")
                    self.assertFalse(out.exists())
                else:
                    self.assertEqual(proc.returncode, 0, f"{label}: a capture whose guard the job can judge in place was refused: " + proc.stdout + proc.stderr)
                    self.assertTrue(out.exists())
        (clone / capture_rel).write_bytes(capture_text.encode("utf-8"))

    @staticmethod
    def _spec_text(pristine: str, mutate, raw: dict[str, str] | None = None) -> bytes:
        """The committed spec with `mutate(spec, profile, clip)` applied, then each sentinel JSON fragment in `raw` swapped for raw text (a
        spelling json.dumps cannot produce: 0170, a duplicate key)."""
        spec = json.loads(pristine)
        profile = next(p for p in spec["profiles"] if p["id"] == "wb_locked")
        clip = next(c for c in spec["clips"] if c["id"] == CLIP_ID)
        spec = mutate(spec, profile, clip) or spec
        text = json.dumps(spec, indent=2, ensure_ascii=False) + "\n"
        for sentinel, replacement in (raw or {}).items():
            assert text.count(sentinel) == 1, sentinel
            text = text.replace(sentinel, replacement)
        return text.encode("utf-8")

    def test_a_gate_spec_the_canonical_loader_refuses_is_refused_not_normalized(self) -> None:
        # adversary A2 on 70af5ced, its own inputs: ConvertFrom-Json read 0170 as 120 and kept the last of two duplicate keys, so the changed field checks
        # admitted spec text tools/gates/output_budget.py load_json refuses. The spec is parsed strictly (RFC 8259, no duplicate key) before a field is read.
        clone = self.tmp / "strictspec-repo"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/gates/output-budget.json"
        pristine = (clone / rel).read_text(encoding="utf-8")

        def set_clip(key: str, value):
            def mutate(spec, profile, clip):
                clip[key] = value
            return mutate

        def set_profile(key: str, value):
            def mutate(spec, profile, clip):
                profile[key] = value
            return mutate

        cases = (
            ("startframe-octal", set_clip("startFrame", "__RAW__"), {'"startFrame": "__RAW__"': '"startFrame": 0170'}),
            ("startframe-dup-string-then-int", set_clip("startFrame", "__RAW__"), {'"startFrame": "__RAW__"': '"startFrame": "120", "startFrame": 120'}),
            ("processing-dup-receipt-then-subset", set_profile("playbackProcessing", "__RAW__"),
             {'"playbackProcessing": "__RAW__"': '"playbackProcessing": "receipt", "playbackProcessing": "subset"'}),
            ("startframe-comment", set_clip("startFrame", "__RAW__"), {'"startFrame": "__RAW__"': '"startFrame": /* frame */ 120'}),
        )
        for label, mutate, raw in cases:
            with self.subTest(label=label):
                proc, out = self._generate_at_committed_tools(clone, rel, self._spec_text(pristine, mutate, raw), f"strictspec-{label}")
                self.refused(proc, "REFERENCE_FRAME_GATE_SPEC_INVALID")
                self.assertFalse(out.exists())

    def test_a_gate_field_whose_key_is_not_its_canonical_spelling_is_refused(self) -> None:
        # adversary A3 on 70af5ced, its own inputs: PowerShell's property lookup ignores letter case, so PlaybackProcessing (and QualityMode, StartFrame,
        # DisableLookAssist) was read as the required field. The canonical exact-key check refuses the missing key; every field is read by its exact name.
        clone = self.tmp / "keyspelling-repo"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/gates/output-budget.json"
        pristine = (clone / rel).read_text(encoding="utf-8")

        def rename(where: str, key: str, new_key: str):
            def mutate(spec, profile, clip):
                target = profile if where == "profile" else clip
                target[new_key] = target.pop(key)
            return mutate

        cases = (("processing", rename("profile", "playbackProcessing", "PlaybackProcessing"), "REFERENCE_FRAME_GATE_PROCESSING_INVALID"),
                 ("quality", rename("profile", "qualityMode", "QualityMode"), "REFERENCE_FRAME_GATE_QUALITY_MODE_INVALID"),
                 ("startframe", rename("clip", "startFrame", "StartFrame"), "REFERENCE_FRAME_GATE_START_FRAME_INVALID"),
                 ("lookassist", rename("profile", "disableLookAssist", "DisableLookAssist"), "REFERENCE_FRAME_GATE_LOOK_ASSIST_INVALID"))
        for label, mutate, code in cases:
            with self.subTest(label=label):
                proc, out = self._generate_at_committed_tools(clone, rel, self._spec_text(pristine, mutate), f"keyspelling-{label}")
                self.refused(proc, code)
                self.assertFalse(out.exists())

    def test_the_gate_profile_and_clip_are_selected_only_by_an_exact_string_id_in_the_root_arrays(self) -> None:
        # the selector reads through the same strict reader (adversary A4 on 70af5ced, an advisory of the same class): a wrapped root, a profiles object
        # in place of the array, a one-item id array and an id that equals the profile only under a culture compare select nothing.
        clone = self.tmp / "selector-repo"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/gates/output-budget.json"
        pristine = (clone / rel).read_text(encoding="utf-8")

        def profiles_object(spec, profile, clip):
            spec["profiles"] = profile

        def id_array(spec, profile, clip):
            profile["id"] = ["wb_locked"]

        def id_zwsp(spec, profile, clip):
            profile["id"] = "wb_locked" + chr(0x200B)

        cases = (("root-array", b"[" + self._spec_text(pristine, lambda *_: None).rstrip(b"\n") + b"]\n", "REFERENCE_FRAME_GATE_SPEC_INVALID"),
                 ("profiles-object", self._spec_text(pristine, profiles_object), "REFERENCE_FRAME_GATE_SPEC_INVALID"),
                 ("id-array", self._spec_text(pristine, id_array), "REFERENCE_FRAME_GATE_PROFILE_UNKNOWN"),
                 ("id-zwsp", self._spec_text(pristine, id_zwsp), "REFERENCE_FRAME_GATE_PROFILE_UNKNOWN"))
        for label, data, code in cases:
            with self.subTest(label=label):
                proc, out = self._generate_at_committed_tools(clone, rel, data, f"selector-{label}")
                self.refused(proc, code)
                self.assertFalse(out.exists())

    def test_a_spec_the_canonical_validator_refuses_for_a_field_the_job_does_not_read_is_refused(self) -> None:
        # adversary A2 on 11337b8f, its own input (wb_locked.expectedQualityMode 2 beside qualityMode '1'), and the same class for other fields the job never
        # reads: the generator runs the canonical validate_spec on the committed bytes, so it emits a job only for a spec the gate itself would accept.
        clone = self.tmp / "canonical-repo"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/gates/output-budget.json"
        pristine = (clone / rel).read_text(encoding="utf-8")

        def profile_field(key: str, value):
            def mutate(spec, profile, clip):
                profile[key] = value
            return mutate

        def other_profile_authority(spec, profile, clip):
            next(p for p in spec["profiles"] if p["id"] != "wb_locked")["selectionAuthority"] = "someone-else"

        def clip_aspect_mode(spec, profile, clip):
            clip["aspect"]["mode"] = "stretched"

        def extra_root_key(spec, profile, clip):
            spec["comment"] = "not in the schema"

        cases = (("adversary-expected-quality-2", profile_field("expectedQualityMode", 2)),
                 ("scale-factor", profile_field("scaleFactor", "2")),
                 ("other-profile-authority", other_profile_authority),
                 ("clip-aspect-mode", clip_aspect_mode),
                 ("extra-root-key", extra_root_key))
        for label, mutate in cases:
            with self.subTest(label=label):
                proc, out = self._generate_at_committed_tools(clone, rel, self._spec_text(pristine, mutate), f"canonical-{label}")
                self.refused(proc, "REFERENCE_FRAME_GATE_SPEC_INVALID")
                self.assertFalse(out.exists())

    def test_a_tooling_capture_script_whose_extra_env_carries_a_validate_script_is_refused(self) -> None:
        # adversary A3 on 11337b8f, its own input: the name and type passed, and the job's two- or three-key hashtable then failed the ValidateScript
        # before the capture started. An attribute whose effect the check cannot decide from the text is refused at generation.
        clone = self.tmp / "validatescript-repo"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/profiling/capture-reference-frame.ps1"
        text = (clone / rel).read_bytes().decode("utf-8")
        mutated = text.replace("[hashtable]$ExtraEnv = @{}", "[ValidateScript({ $_.Count -le 1 })][hashtable]$ExtraEnv = @{}")
        self.assertNotEqual(mutated, text, "mutation anchor vanished")
        proc, out = self._generate_at_committed_tools(clone, rel, mutated.encode("utf-8"), "validatescript")
        self.refused(proc, "REFERENCE_FRAME_CAPTURE_SCRIPT_PREDATES_GATE_PROFILE")
        self.assertFalse(out.exists())

    def test_an_identifier_parameter_with_a_trailing_line_feed_or_another_letter_case_never_binds(self) -> None:
        # adversary A1 on 11337b8f, its own input: -GateProfile 'wb_locked' + LF passed ValidatePattern ('$' matches before a final LF) and, with a spec
        # id to match, ended the job's capture command before -StartFrame and -ExtraEnv. Every pattern is anchored at \z and case-sensitive.
        clone = self.tmp / "lf-repo"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/gates/output-budget.json"
        pristine = (clone / rel).read_text(encoding="utf-8")

        def id_lf(spec, profile, clip):
            # a second profile whose id is the LF spelling, so the plain wb_locked cases below still find theirs
            spec["profiles"].append(dict(profile, id="wb_locked\n"))
        self._generate_at_committed_tools(clone, rel, self._spec_text(pristine, id_lf), "lf-spec")
        base = {"-SourceCommit": self.head, "-BuildManifestSha256": MANIFEST_SHA, "-ClipId": CLIP_ID, "-GateProfile": "wb_locked"}
        cases = (("adversary-gate-profile-lf", "-GateProfile", "wb_locked\n"), ("gate-profile-upper", "-GateProfile", "WB_LOCKED"),
                 ("source-commit-lf", "-SourceCommit", self.head + "\n"), ("source-commit-upper", "-SourceCommit", self.head.upper()),
                 ("tools-commit-lf", "-ToolsCommit", self.head + "\n"), ("manifest-lf", "-BuildManifestSha256", MANIFEST_SHA + "\n"),
                 ("manifest-upper", "-BuildManifestSha256", MANIFEST_SHA.upper()), ("clip-lf", "-ClipId", CLIP_ID + "\n"))
        for label, name, value in cases:
            with self.subTest(label=label):
                args = dict(base)
                args[name] = value
                out = self.tmp / f"lf-{label}.job.ps1"
                flat = [item for pair in args.items() for item in pair]
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR), *flat,
                             "-GpuPlaybackRecon", "off", "-RepoRoot", str(clone), "-OutFile", str(out)])
                self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertNotIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
                self.assertFalse(out.exists())

    def test_a_tooling_capture_script_that_cannot_bind_an_argument_the_job_passes_is_refused(self) -> None:
        # adversary A1 on cc0944cb, its own inputs (a [ValidateRange(10, 29)] on -Seconds the job passes 30 to; an [Alias('ExtraEnv')] on -SettleMs beside the
        # real -ExtraEnv, a ParameterNameConflictsWithAlias at binding), and the rest of its class: the check covers EVERY argument the job passes, and a
        # mandatory parameter the job never passes would stop binding too. Each is refused at generation, typed, with no job written.
        clone = self.tmp / "bindall-repo"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/profiling/capture-reference-frame.ps1"
        text = (clone / rel).read_bytes().decode("utf-8")
        cases = (("adversary-seconds-range", "[int]$Seconds = 30,", "[ValidateRange(10, 29)][int]$Seconds = 29,"),
                 ("adversary-alias-extra-env", "[int]$SettleMs = 3000,", "[Alias('ExtraEnv')][int]$SettleMs = 3000,"),
                 ("presented-frames-range", "[int]$PresentedFrames = -1,", "[ValidateRange(0, 100000)][int]$PresentedFrames = 0,"),
                 ("profile-id-set", "[string]$ProfileId = 'shipping-default',", "[ValidateSet('shipping-default')][string]$ProfileId = 'shipping-default',"),
                 ("commit-pattern", "[string]$Commit = '',", "[ValidatePattern('^x')][string]$Commit = '',"),
                 ("new-mandatory-parameter", "[string]$Commit = '',", "[string]$Commit = '',\n    [Parameter(Mandatory = $true)][string]$Venue,"),
                 ("common-parameter-name", "[int]$SettleMs = 3000,", "[int]$ErrorAction = 3000,"))
        for label, anchor, replacement in cases:
            with self.subTest(label=label):
                self.assertEqual(text.count(anchor), 1, f"mutation anchor vanished: {anchor}")
                proc, out = self._generate_at_committed_tools(clone, rel, text.replace(anchor, replacement).encode("utf-8"), f"bindall-{label}")
                self.refused(proc, "REFERENCE_FRAME_CAPTURE_SCRIPT_PREDATES_GATE_PROFILE")
                self.assertFalse(out.exists())

    def test_replace_refs_never_change_the_bytes_the_job_is_built_from(self) -> None:
        # adversary A3 on cc0944cb (bytes read are not the committed blob) and A4 on dfa94523 (a replace ref on the TOOLING COMMIT itself made git resolve another
        # tree, whose spec blob then passed the blob proof while the job recorded the original commit). The generator runs git with replace objects off
        # (GIT_NO_REPLACE_OBJECTS=1, inherited by every git it starts), so a blob or commit replace ref never changes what is read: the job is built from the
        # committed bytes of the commit it records. The blob proof itself (one read, proven by git's object id) is pinned by the differential test below.
        clone = self.tmp / "replace-repo"
        self.clone_fixture_repo(clone, self.head)
        spec_rel, capture_rel = "tools/gates/output-budget.json", "tools/profiling/capture-reference-frame.ps1"
        # the committed blobs (a working-tree copy can differ by line endings)
        committed_spec = _git("show", f"{self.head}:{spec_rel}")
        committed_capture = _git("show", f"{self.head}:{capture_rel}")
        # the commit-replace case's alternate: a valid spec (one extra space), so the replacement commit would emit if git honoured it
        alternate = self.tmp / "replace-alternate"
        self.clone_fixture_repo(alternate, self.head)
        (alternate / spec_rel).write_bytes(committed_spec.replace(b'"profiles"', b' "profiles"', 1))
        subprocess.run(["git", "-C", str(alternate), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-a", "-m", "alternate"], check=True)
        alt_commit = _git("rev-parse", "HEAD", cwd=alternate).decode().strip()
        subprocess.run(["git", "-C", str(clone), "fetch", "-q", str(alternate), alt_commit], check=True)

        def blob_replace(rel: str, stand_in: bytes):
            original = _git("rev-parse", f"HEAD:{rel}", cwd=clone).decode().strip()
            replacement = subprocess.run(["git", "-C", str(clone), "hash-object", "-w", "--stdin"], input=stand_in, capture_output=True, check=True).stdout.decode().strip()
            return original, replacement
        cases = (("spec-blob",) + blob_replace(spec_rel, committed_spec.replace(b'"profiles"', b' "profiles"', 1)),
                 ("capture-blob",) + blob_replace(capture_rel, committed_capture.replace(b"\n", b"\n ", 1)),
                 ("adversary-A4-tools-commit", self.head, alt_commit))
        for label, original, replacement in cases:
            with self.subTest(label=label):
                subprocess.run(["git", "-C", str(clone), "replace", "-f", original, replacement], check=True)
                try:
                    out = self.tmp / f"replace-{label}.job.ps1"
                    proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                                 "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID,
                                 "-RepoRoot", str(clone), "-OutFile", str(out)])
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    job = out.read_text(encoding="utf-8")
                    self.assertIn(f"$GateSpecSha256 = '{hashlib.sha256(committed_spec).hexdigest()}'", job, "the job was built from a replacement spec")
                    self.assertEqual(self.bundle(job)["capture-reference-frame.ps1"][0], hashlib.sha256(committed_capture).hexdigest(), "the job bundles a replacement capture")
                finally:
                    subprocess.run(["git", "-C", str(clone), "replace", "-d", original], check=True)

    def test_an_ambient_git_trace_never_reaches_a_file_through_the_generator(self) -> None:
        # adversary A8 on dfa94523 (pre-existing, same class as A4: the ambient git environment steering the generator's git): GIT_TRACE* names a file git appends
        # to, which could be the tracked consent file. The generator removes every GIT_TRACE* variable from its own environment before it runs git.
        trace = self.tmp / "git-trace-target.txt"
        out = self.tmp / "gittrace.job.ps1"
        env = {**os.environ, "GIT_TRACE": str(trace), "GIT_TRACE2_EVENT": str(trace), "GIT_TRACE_SETUP": str(trace)}
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertFalse(trace.exists(), "a git started by the generator wrote the ambient GIT_TRACE target")

    def test_a_git_trace_target_named_by_git_config_stays_off_whatever_the_ambient_trace_variables_say(self) -> None:
        # adversary A2 on ecf8ffd5, its own input, and its class: Trace2 falls back to the system and global config ([trace2] eventTarget / normalTarget /
        # perfTarget) when its variable is unset, so REMOVING an explicit GIT_TRACE2_EVENT=0 (the r3 fix) turned the config's target on. The generator now
        # sets every trace variable to '0', which overrides any config target, instead of removing it.
        # adversary pass-10 A10 on 24c6bc6d: the generator removes GIT_CONFIG_GLOBAL, so a target named there was never loaded and the config-only case passed
        # vacuously. The target is now in the global config git finds through HOME (which the generator leaves alone), and a control proves git loads it.
        for label, ambient in (("adversary-A2-explicit-zero", {"GIT_TRACE2_EVENT": "0"}),
                               ("explicit-zeros", {"GIT_TRACE": "0", "GIT_TRACE2": "0", "GIT_TRACE2_PERF": "0"}),
                               ("config-only", {})):
            with self.subTest(label=label):
                trace = self.tmp / f"git-config-trace-{label}.txt"
                home = self.tmp / f"git-config-trace-home-{label}"
                home.mkdir(exist_ok=True)
                target = str(trace).replace("\\", "/")
                (home / ".gitconfig").write_text(f"[trace2]\n\teventTarget = {target}\n\tnormalTarget = {target}\n\tperfTarget = {target}\n", encoding="utf-8")
                env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
                env["HOME"] = str(home)
                # control: with no trace variable set, git writes the target this config names, so the assertion below is not vacuous
                control = subprocess.run(["git", "-C", str(self.repo), "rev-parse", "HEAD"], capture_output=True, env=env)
                self.assertEqual(control.returncode, 0, control.stderr)
                self.assertTrue(trace.exists(), "control: git never loaded the trace target, so this case proves nothing")
                trace.unlink()
                env.update(ambient)
                out = self.tmp / f"gitconfigtrace-{label}.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertFalse(trace.exists(), "a git started by the generator wrote the trace target its config names")

    def test_a_partial_clone_never_fetches_a_missing_object_while_the_generator_reads(self) -> None:
        # adversary A1 on fbe63bbc, its own input: removing every inherited GIT_* variable also removed a caller's GIT_NO_LAZY_FETCH=1, so in a partial clone the
        # spec read fetched the missing blob from the promisor remote (writing the object store) before the unknown profile was refused. The generator sets
        # GIT_NO_LAZY_FETCH=1 itself: a missing object is an error, never a fetch.
        server_config = self.tmp / "promisor-server.gitconfig"
        server_config.write_text("[uploadpack]\n\tallowFilter = true\n\tallowAnySHA1InWant = true\n", encoding="utf-8")
        clone = self.tmp / "promisor-clone"
        serve = {**os.environ, "GIT_CONFIG_GLOBAL": str(server_config)}
        subprocess.run(["git", "clone", "-q", "--depth", "1", "--single-branch", "--filter=blob:none", "--no-checkout", ROOT.as_uri(), str(clone)], check=True, env=serve)
        if _git("rev-parse", "HEAD", cwd=clone).decode().strip() != self.head:
            self.skipTest("the shallow clone's HEAD is not this checkout's HEAD")
        spec_rel = "tools/gates/output-budget.json"
        # everything under tools/ but the spec, so the admission sources are present and only the spec blob is missing
        subprocess.run(["git", "-C", str(clone), "sparse-checkout", "set", "--no-cone", "/tools/", f"!/{spec_rel}"], check=True, env=serve)
        subprocess.run(["git", "-C", str(clone), "checkout", "-q", self.head], check=True, env=serve)
        subprocess.run(["git", "-C", str(clone), "update-ref", "refs/remotes/fork/master", self.head], check=True)
        spec_blob = _git("rev-parse", f"HEAD:{spec_rel}", cwd=clone).decode().strip()
        no_fetch = {**os.environ, "GIT_NO_LAZY_FETCH": "1"}

        # adversary pass-10 A1 on 24c6bc6d: git older than 2.44 ignores GIT_NO_LAZY_FETCH, so this check itself could fetch the blob and then skip. The probe
        # runs in no repository (fetch-free), and the check passes --no-lazy-fetch, which such a git refuses instead of fetching.
        if subprocess.run(["git", "--no-lazy-fetch", "version"], capture_output=True, env=no_fetch).returncode != 0:
            self.skipTest("this git predates --no-lazy-fetch (2.44); the generator's refusal of such a git is pinned by the shim test below")

        def spec_blob_present() -> bool:
            return subprocess.run(["git", "--no-lazy-fetch", "-C", str(clone), "cat-file", "-e", spec_blob], capture_output=True, env=no_fetch).returncode == 0
        if spec_blob_present():
            self.skipTest("the clone already holds the spec blob: this git did not make a partial clone")
        for label, ambient in (("adversary-A1-caller-no-lazy-fetch", {"GIT_NO_LAZY_FETCH": "1"}), ("no-caller-setting", {})):
            with self.subTest(label=label):
                env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
                env.update(ambient)
                out = self.tmp / f"promisor-{label}.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID,
                             "-GateProfile", "missing_profile", "-RepoRoot", str(clone), "-OutFile", str(out)], env=env)
                self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertFalse(out.exists())
                self.assertFalse(spec_blob_present(), "a git started by the generator fetched the missing spec blob into the partial clone")

    def test_a_git_that_cannot_honour_the_no_lazy_fetch_switch_is_refused_before_any_read(self) -> None:
        # adversary pass-10 A1 on 24c6bc6d, its class: git older than 2.44 ignores GIT_NO_LAZY_FETCH, so in a partial clone a read still fetched a missing blob.
        # The generator proves the git it runs knows the switch (git --no-lazy-fetch version: the option and the variable arrived together, in 2.44) and refuses,
        # typed, before any repository read, for both ways a git is found: PowerShell's command lookup (& git) and CreateProcess (Invoke-DvGit, Start-Process,
        # the Python resolver). An older git is simulated by a stand-in that refuses the option the way such a git does.
        real_git = shutil.which("git")
        self.assertIsNotNone(real_git)
        findstr = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "findstr.exe"
        self.assertTrue(findstr.is_file(), findstr)
        cases = []
        # & git finds git.cmd first (PATHEXT); it refuses --no-lazy-fetch with git's own exit 129 and hands every other call to the real git
        cmd_dir = self.tmp / "old-git-cmd"
        cmd_dir.mkdir(exist_ok=True)
        (cmd_dir / "git.cmd").write_text(
            "@echo off\r\n"
            "if \"%~1\"==\"--no-lazy-fetch\" (\r\n  echo unknown option: --no-lazy-fetch 1>&2\r\n  exit /b 129\r\n)\r\n"
            f"\"{real_git}\" %*\r\nexit /b %ERRORLEVEL%\r\n", encoding="ascii")
        cases.append(("powershell-lookup", str(cmd_dir)))
        # CreateProcess finds only git.exe: a git.cmd that forwards (so & git passes) ahead of a git.exe that is not git at all
        fwd_dir = self.tmp / "fwd-git-cmd"
        fwd_dir.mkdir(exist_ok=True)
        (fwd_dir / "git.cmd").write_text(f"@echo off\r\n\"{real_git}\" %*\r\nexit /b %ERRORLEVEL%\r\n", encoding="ascii")
        exe_dir = self.tmp / "not-git-exe"
        exe_dir.mkdir(exist_ok=True)
        shutil.copyfile(findstr, exe_dir / "git.exe")
        cases.append(("createprocess-lookup", str(fwd_dir) + os.pathsep + str(exe_dir)))
        for label, front in cases:
            with self.subTest(label=label):
                env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
                env["PATH"] = front + os.pathsep + os.environ.get("PATH", "")
                out = self.tmp / f"oldgit-{label}.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID,
                             "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
                self.assertEqual(proc.returncode, REFUSED_EXIT, proc.stdout + proc.stderr)
                self.assertIn("CODE=REFERENCE_FRAME_GIT_NO_LAZY_FETCH_UNSUPPORTED", proc.stdout)
                self.assertFalse(out.exists())

    def test_no_attributes_file_or_worktree_gitattributes_runs_a_filter_under_the_generators_git_environment(self) -> None:
        # adversary pass-10 A2 on 24c6bc6d, its own input and its class: removing every GIT_* variable also removed a caller's GIT_CONFIG_COUNT override of
        # core.attributesFile, so a clean filter the global config names ran in DualVenueRunner's `hash-object` of the consent file and wrote a file. The
        # generator's own git environment reads NO attributes file: the in-tree ones from the empty tree (GIT_ATTR_SOURCE), never core.attributesFile or the
        # system attributes file, whatever the caller set. The block is run AS IT STANDS in the generator (between its markers), then the read the finding names,
        # with a relative path: git 2.56 for Windows selects no filter for the backslash path DualVenueRunner passes, so the generator alone shows nothing.
        # adversary pass-11 A3 on 34c6ac66, its own input: GIT_ATTR_SOURCE=HEAD (the r5 first fix) read a COMMITTED filter row the working copy omits, whose
        # driver the user config names, so the filter ran; the committed-row case pins it (its control reads the committed row the way that fix did).
        text = GENERATOR.read_text(encoding="utf-8")
        begin, end = "# --- GIT ENVIRONMENT (begin", "# --- GIT ENVIRONMENT (end) ---"
        self.assertEqual((text.count(begin), text.count(end)), (1, 1))
        block = text[text.index(begin):text.index(end)]
        repo = self.tmp / "attr-filter-repo"
        self.clone_fixture_repo(repo, self.head)
        consent_rel = "tools/profiling/dual-venue/venue-clip-consent.json"
        committed_blob = _git("rev-parse", f"HEAD:{consent_rel}", cwd=repo).decode().strip()
        probe = self.tmp / "attr-filter-probe.txt"
        attributes = self.tmp / "attr-filter.attributes"
        attributes.write_text("venue-clip-consent.json filter=proof\n", encoding="ascii")
        empty_attributes = self.tmp / "attr-filter-empty.attributes"
        empty_attributes.write_text("", encoding="ascii")
        filter_row = b"tools/profiling/dual-venue/*.json filter=proof\n"
        # the committed-row repository: a commit adds the filter row to .gitattributes, and the working copy is put back without it
        committed_repo = self.tmp / "attr-filter-committed-repo"
        self.clone_fixture_repo(committed_repo, self.head)
        committed_pristine = (committed_repo / ".gitattributes").read_bytes()
        (committed_repo / ".gitattributes").write_bytes(committed_pristine + filter_row)
        subprocess.run(["git", "-C", str(committed_repo), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-m", "filter row",
                        "--", ".gitattributes"], check=True)
        (committed_repo / ".gitattributes").write_bytes(committed_pristine)
        self.assertEqual(_git("rev-parse", f"HEAD:{consent_rel}", cwd=committed_repo).decode().strip(), committed_blob)
        worktree_attributes = repo / ".gitattributes"
        pristine_attributes = worktree_attributes.read_bytes()
        for label, target, global_attributes, caller, dirty, control_extra in (
                ("global-attributes-file", repo, True, {}, False, {}),
                ("adversary-A2-caller-override", repo, True, {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "core.attributesFile",
                                                              "GIT_CONFIG_VALUE_0": str(empty_attributes).replace("\\", "/")}, False, {}),
                ("dirty-worktree-gitattributes", repo, False, {}, True, {}),
                ("adversary-pass11-A3-committed-row", committed_repo, False, {}, False, {"GIT_ATTR_SOURCE": "HEAD"})):
            with self.subTest(label=label):
                # relative to the repository (-C): git 2.56 for Windows applies attributes to a relative path in every case here, but not always to an
                # absolute one (with an attribute tree source, not even with forward slashes), so a relative path is the read that shows a filter
                consent = consent_rel
                script = self.tmp / f"attr-filter-read-{label}.ps1"
                script.write_text("$ErrorActionPreference = 'Stop'\n" + block + f"\n& git -C {_q(str(target))} hash-object -- {_q(consent)}\nexit $LASTEXITCODE\n",
                                  encoding="utf-8")
                home = self.tmp / f"attr-filter-home-{label}"
                home.mkdir(exist_ok=True)
                config = "[filter \"proof\"]\n\tclean = tee \\\"$PROOF_PROBE\\\"\n"
                if global_attributes:
                    config = f"[core]\n\tattributesFile = {str(attributes).replace(chr(92), '/')}\n" + config
                (home / ".gitconfig").write_text(config, encoding="utf-8")
                worktree_attributes.write_bytes(pristine_attributes + (filter_row if dirty else b""))
                try:
                    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
                    env.update({"HOME": str(home), "PROOF_PROBE": str(probe)})
                    # control: the filter is live for this read without the generator's environment, so the assertion below is not vacuous
                    probe.unlink(missing_ok=True)
                    control = subprocess.run(["git", "-C", str(target), "hash-object", "--", consent], capture_output=True, env={**env, **control_extra})
                    self.assertEqual(control.returncode, 0, control.stderr)
                    self.assertTrue(probe.exists(), "control: the configured clean filter did not run, so this case proves nothing")
                    probe.unlink()
                    proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(script)], env={**env, **caller})
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    self.assertEqual(proc.stdout.strip(), committed_blob, "the read no longer hashes the unchanged checkout to its committed blob")
                    self.assertFalse(probe.exists(), "a clean filter ran under the generator's git environment and wrote a file")
                finally:
                    worktree_attributes.write_bytes(pristine_attributes)
                    probe.unlink(missing_ok=True)

    def test_a_committed_crlf_checkout_of_the_consent_or_the_venue_table_is_admitted_as_unchanged(self) -> None:
        # adversary pass-21 A6 on 004bde6a, its own input: a committed attributes row 'tools/profiling/dual-venue/venues.json text eol=crlf' (and, in a second
        # repository, the same row for venue-clip-consent.json), core.autocrlf=false, and the clean checkout git writes from it (LF blob, CRLF working file).
        # The generator's git reads no attributes (GIT_ATTR_SOURCE = the empty tree), so DualVenueRunner's hash-object hashed the CRLF bytes raw and the
        # untouched checkout was refused ADMISSION_SOURCE_DIRTY. A working copy whose line-ending normalisation (each CR before LF dropped, as git's own
        # `text` conversion does) is the committed blob is unchanged; an edit is still dirty, and a committed raw-CRLF blob (-text) is still admitted.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        dv = "tools/profiling/dual-venue"
        for label, leaf, row in (("adversary-pass21-A6-venue-table", "venues.json", "text eol=crlf"),
                                 ("adversary-pass21-A6-consent", "venue-clip-consent.json", "text eol=crlf"),
                                 ("control-raw-crlf-blob", "venues.json", "-text")):
            with self.subTest(label=label):
                repo = self.tmp / f"eol-{label}"
                self.clone_fixture_repo(repo, self.head)

                def git(*args: str) -> bytes:
                    return subprocess.run(["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                                          check=True, capture_output=True, env=env).stdout
                git("config", "core.autocrlf", "false")
                target = repo / dv / leaf
                attributes = repo / ".gitattributes"
                attributes.write_bytes(attributes.read_bytes() + f"\n{dv}/{leaf} {row}\n".encode("ascii"))
                if row == "-text":
                    # the blob itself holds CRLF: the working copy is the blob byte for byte
                    target.write_bytes(target.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
                    git("commit", "-q", "-m", "raw crlf", "--", ".gitattributes", f"{dv}/{leaf}")
                else:
                    git("commit", "-q", "-m", "eol=crlf", "--", ".gitattributes")
                    target.unlink()
                    git("checkout", "--", f"{dv}/{leaf}")
                    self.assertNotIn(b"\r\n", git("cat-file", "blob", f"HEAD:{dv}/{leaf}"), "premise: the committed blob is LF")
                git("update-ref", "refs/remotes/fork/master", git("rev-parse", "HEAD").decode().strip())
                self.assertIn(b"\r\n", target.read_bytes(), "premise: the working copy is CRLF")
                self.assertEqual(git("status", "--porcelain", "--", f"{dv}/{leaf}"), b"", "premise: git itself reads the checkout as unchanged")
                out = self.tmp / f"eol-{label}.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(repo), "-OutFile", str(out)], env=env)
                self.assertNotIn("ADMISSION_SOURCE_DIRTY", proc.stdout, "adversary pass-21 A6: an unchanged CRLF checkout was refused as dirty")
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
                # control: an edit (one byte more) is still dirty
                target.write_bytes(target.read_bytes() + b" ")
                edited = self.tmp / f"eol-{label}-edited.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(repo), "-OutFile", str(edited)], env=env)
                self.assertEqual(proc.returncode, REFUSED_EXIT, proc.stdout + proc.stderr)
                self.assertIn("CODE=ADMISSION_SOURCE_DIRTY", proc.stdout)
                self.assertFalse(edited.exists())

    def test_a_crlf_edit_of_a_file_whose_committed_attributes_turn_conversion_off_is_still_dirty(self) -> None:
        # adversary r10 pass A1 on d3253915, its own input: a committed `-text` row for venues.json (and, in a second repository, for the consent file), the
        # blob left LF, core.autocrlf=false, and the working copy rewritten with CRLF. Under git's own rules that is an edit (git status: modified), and the
        # r10 line-ending fallback accepted it. The fallback applies only when the committed attributes make git convert the path (text set, or eol set with
        # text unspecified); control: the same CRLF bytes under a committed `text` row are unchanged to git and admitted.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        dv = "tools/profiling/dual-venue"
        for label, leaf, row, admitted in (("adversary-r10-A1-venue-table", "venues.json", "-text", False),
                                           ("adversary-r10-A1-consent", "venue-clip-consent.json", "-text", False),
                                           ("control-text-row", "venues.json", "text", True)):
            with self.subTest(label=label):
                repo = self.tmp / f"eol-edit-{label}"
                self.clone_fixture_repo(repo, self.head)

                def git(*args: str) -> bytes:
                    return subprocess.run(["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                                          check=True, capture_output=True, env=env).stdout
                git("config", "core.autocrlf", "false")
                target = repo / dv / leaf
                attributes = repo / ".gitattributes"
                attributes.write_bytes(attributes.read_bytes() + f"\n{dv}/{leaf} {row}\n".encode("ascii"))
                git("commit", "-q", "-m", row, "--", ".gitattributes")
                git("update-ref", "refs/remotes/fork/master", git("rev-parse", "HEAD").decode().strip())
                self.assertNotIn(b"\r\n", git("cat-file", "blob", f"HEAD:{dv}/{leaf}"), "premise: the committed blob is LF")
                target.write_bytes(target.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
                # git diff compares content after git's conversion (git status reports any size change as modified without re-hashing)
                differs = subprocess.run(["git", "-C", str(repo), "diff", "--quiet", "--", f"{dv}/{leaf}"], capture_output=True, env=env).returncode
                self.assertEqual(differs == 0, admitted, f"premise: git's own verdict on the CRLF working copy (git diff --quiet exit {differs})")
                out = self.tmp / f"eol-edit-{label}.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(repo), "-OutFile", str(out)], env=env)
                if admitted:
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
                else:
                    self.assertEqual(proc.returncode, REFUSED_EXIT, "adversary r10 A1: a CRLF edit of a -text file was admitted: " + proc.stdout + proc.stderr)
                    self.assertIn("CODE=ADMISSION_SOURCE_DIRTY", proc.stdout)
                    self.assertFalse(out.exists())

    def test_a_crlf_edit_of_a_minus_text_file_is_dirty_under_core_autocrlf_true_too(self) -> None:
        # adversary r10 pass-2 A1 on d5df4dd2, its own input: the r10 A1 repository (a committed `-text` row for venues.json, and in a second repository for
        # the consent file, the blob left LF, the working copy rewritten with CRLF) with core.autocrlf=true and core.safecrlf=false. The generator's git reads
        # no attributes, so its filtered hash-object applied autocrlf and converted the edit to the committed blob: the -text check, which ran only after a
        # mismatch, never ran, and the edit was admitted. git's own verdict is "modified". Controls: the same CRLF bytes under a committed `text` row, which
        # git converts (unchanged to git, admitted), and the untouched LF checkout of the `-text` file (admitted).
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        dv = "tools/profiling/dual-venue"
        # adversary r11 pass on 93d944d4, A1 and A2, their own inputs: the legacy spelling of -text (`!text !eol -crlf`: git reads the crlf attribute when
        # text is unspecified) with a CRLF edit, and a committed `-text !eol working-tree-encoding=UTF-16LE` row with git's own untouched UTF-16LE checkout
        # (git re-encodes it to the UTF-8 blob, so it is unchanged to git and must be admitted).
        for label, leaf, row, mode, admitted in (("adversary-r10p2-A1-venue-table", "venues.json", "-text", "crlf", False),
                                                 ("adversary-r10p2-A1-consent", "venue-clip-consent.json", "-text", "crlf", False),
                                                 ("control-text-row-crlf", "venues.json", "text", "crlf", True),
                                                 ("control-minus-text-untouched", "venues.json", "-text", "untouched", True),
                                                 ("adversary-r11-A1-legacy-crlf-venue-table", "venues.json", "!text !eol -crlf", "crlf", False),
                                                 ("adversary-r11-A1-legacy-crlf-consent", "venue-clip-consent.json", "!text !eol -crlf", "crlf", False),
                                                 ("adversary-r11-A2-utf16-venue-table", "venues.json", "-text !eol working-tree-encoding=UTF-16LE", "recheckout", True),
                                                 ("adversary-r11-A2-utf16-consent", "venue-clip-consent.json", "-text !eol working-tree-encoding=UTF-16LE", "recheckout", True),
                                                 # the committed attributes are now visible to the comparison, so a committed filter row is refused before any
                                                 # hash-object runs: the configured driver (it would leave a marker) never runs
                                                 ("r11-committed-filter-row", "venues.json", "filter=audit", "filter", False)):
            with self.subTest(label=label):
                repo = self.tmp / f"autocrlf-edit-{label}"
                self.clone_fixture_repo(repo, self.head)

                def git(*args: str) -> bytes:
                    return subprocess.run(["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                                          check=True, capture_output=True, env=env).stdout
                git("config", "core.autocrlf", "false")
                target = repo / dv / leaf
                attributes = repo / ".gitattributes"
                attributes.write_bytes(attributes.read_bytes() + f"\n{dv}/{leaf} {row}\n".encode("ascii"))
                git("commit", "-q", "-m", row, "--", ".gitattributes")
                git("update-ref", "refs/remotes/fork/master", git("rev-parse", "HEAD").decode().strip())
                git("config", "core.autocrlf", "true")
                git("config", "core.safecrlf", "false")
                self.assertNotIn(b"\r\n", git("cat-file", "blob", f"HEAD:{dv}/{leaf}"), "premise: the committed blob is LF")
                if mode == "crlf":
                    target.write_bytes(target.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
                elif mode == "recheckout":
                    target.unlink()
                    git("checkout", "--", f"{dv}/{leaf}")
                    self.assertEqual(target.read_bytes()[1:2], b"\x00", "premise: git's own checkout is UTF-16LE")
                else:
                    self.assertNotIn(b"\r\n", target.read_bytes(), "premise: the untouched -text checkout is LF")
                marker = self.tmp / f"autocrlf-edit-{label}.filter-ran"
                if mode == "filter":
                    git("config", "filter.audit.clean", f"touch '{marker.as_posix()}' && cat")
                else:
                    differs = subprocess.run(["git", "-C", str(repo), "diff", "--quiet", "--", f"{dv}/{leaf}"], capture_output=True, env=env).returncode
                    self.assertEqual(differs == 0, admitted, f"premise: git's own verdict on the working copy (git diff --quiet exit {differs})")
                out = self.tmp / f"autocrlf-edit-{label}.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(repo), "-OutFile", str(out)], env=env)
                if admitted:
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
                else:
                    self.assertEqual(proc.returncode, REFUSED_EXIT, "adversary r10 pass-2 A1 / r11 A1: a CRLF edit of a -text file was admitted under autocrlf=true: " + proc.stdout + proc.stderr)
                    self.assertIn("CODE=ADMISSION_SOURCE_DIRTY", proc.stdout)
                    self.assertFalse(out.exists())
                self.assertFalse(marker.exists(), "a committed filter driver ran during admission")

    def test_admission_reads_only_the_attributes_committed_at_its_revision(self) -> None:
        # adversary r11 pass-2 on 15fb5be1, A1, A2 and A3, their own inputs. A1: a committed literal `filter=unset` (venue table) or `filter=unspecified`
        # (consent) printed like git's own states in `check-attr filter`, so it passed and the unchanged source was admitted. A2: a committed
        # `-text !eol filter=audit` row with `text eol=lf -filter` in info/attributes (which git ranks above the committed rows), core.safecrlf=false and a
        # CRLF working copy: the local row hid the filter and converted the edit. Its isolated form: a committed `-text !eol` row, `text eol=lf` in
        # info/attributes, a CRLF edit. A3: the committed root .gitattributes (`-text !eol filter=audit` for the consent) is not in the object store, so git
        # reads that layer as absent (exit 0, unspecified), and core.autocrlf=true converts a CRLF edit. Each is refused, typed, and nothing is written.
        # Control: an info/attributes file that holds only a comment and a blank line, with an untouched source, is admitted.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        dv = "tools/profiling/dual-venue"
        consent = "venue-clip-consent.json"
        for label, leaf, row, setup, admitted in (("adversary-r11p2-A1-filter-unset-venue-table", "venues.json", "filter=unset", "untouched", False),
                                                  ("adversary-r11p2-A1-filter-unspecified-consent", consent, "filter=unspecified", "untouched", False),
                                                  ("adversary-r11p2-A2-info-attributes-venue-table", "venues.json", "-text !eol filter=audit", "info-crlf", False),
                                                  ("adversary-r11p2-A2-isolated-info-attributes-consent", consent, "-text !eol", "info-crlf", False),
                                                  ("control-info-attributes-comment-only", "venues.json", "-text !eol", "info-comment", True),
                                                  # adversary r13 pass on 2e553c1f A4, its own input: a comment-only info/attributes that starts with a
                                                  # UTF-8 byte order mark (git skips it) was refused as if it held a row
                                                  ("adversary-r13-A4-bom-comment-only-info-attributes", "venues.json", "-text !eol", "info-bom-comment", True),
                                                  ("adversary-r11p2-A3-missing-attributes-blob-consent", consent, "-text !eol filter=audit", "missing-blob", False)):
            with self.subTest(label=label):
                repo = self.tmp / f"committed-attrs-{label}"
                self.clone_fixture_repo(repo, self.head)

                def git(*args: str) -> bytes:
                    return subprocess.run(["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                                          check=True, capture_output=True, env=env).stdout
                git("config", "core.autocrlf", "false")
                git("config", "core.safecrlf", "false")
                target = repo / dv / leaf
                attributes = repo / ".gitattributes"
                attributes.write_bytes(attributes.read_bytes() + f"\n{dv}/{leaf} {row}\n".encode("ascii"))
                git("commit", "-q", "-m", row, "--", ".gitattributes")
                git("update-ref", "refs/remotes/fork/master", git("rev-parse", "HEAD").decode().strip())
                self.assertNotIn(b"\r\n", git("cat-file", "blob", f"HEAD:{dv}/{leaf}"), "premise: the committed blob is LF")
                if setup.startswith("info-"):
                    info = Path(git("rev-parse", "--git-path", "info/attributes").decode().strip())
                    info = info if info.is_absolute() else repo / info
                    info.parent.mkdir(parents=True, exist_ok=True)
                    local = "text eol=lf -filter" if "filter" in row else "text eol=lf"
                    info.write_bytes(f"{dv}/{leaf} {local}\n".encode("ascii") if setup == "info-crlf"
                                     else b"\xef\xbb\xbf# local comments only\n\n" if setup == "info-bom-comment" else b"# a comment only\n\n")
                    if setup == "info-bom-comment":
                        listed = git("-c", "core.attributesFile=/dev/null", "check-attr", "-z", "--all", "--", f"{dv}/{leaf}")
                        self.assertNotIn(b"\0eol\0", listed, "premise: git reads the BOM-led comment as a comment, not a row")
                if setup in ("info-crlf", "missing-blob"):
                    target.write_bytes(target.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
                if setup == "missing-blob":
                    git("config", "core.autocrlf", "true")
                    blob = git("rev-parse", "HEAD:.gitattributes").decode().strip()
                    loose = repo / ".git" / "objects" / blob[:2] / blob[2:]
                    os.chmod(loose, stat.S_IREAD | stat.S_IWRITE)
                    loose.unlink()
                    gone = subprocess.run(["git", "-C", str(repo), "cat-file", "-e", blob], capture_output=True, env=env).returncode
                    self.assertNotEqual(gone, 0, "premise: the committed root .gitattributes blob is not in the object store")
                out = self.tmp / f"committed-attrs-{label}.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(repo), "-OutFile", str(out)], env=env)
                if admitted:
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
                else:
                    self.assertEqual(proc.returncode, REFUSED_EXIT, f"adversary r11 pass-2 {label}: the source was admitted: " + proc.stdout + proc.stderr)
                    self.assertIn("CODE=ADMISSION_SOURCE_DIRTY", proc.stdout)
                    self.assertFalse(out.exists())

    def test_every_admission_read_names_the_one_revision_resolved_first(self) -> None:
        # adversary r11 pass-2 A4 on 15fb5be1, its own input: commit A has the LF consent under `-text !eol` and no filter; commit B keeps that blob and
        # replaces the row with `text eol=lf filter=audit` (no audit driver configured); the working consent is CRLF, core.autocrlf=false,
        # core.safecrlf=false; HEAD moves from A to B after the attribute check returns and before the hash runs. The check passed under A and the hash
        # converted under B, so the edit was admitted. Advisory r11 pass-2 A6 (and r11 pass-1 A4), the same class one level up: HEAD moves after the
        # venue table is read and before the consent is, and admission returned table A with headCommit B. A seam in the module's own scope wraps
        # Invoke-DvGit and moves the branch at that instant. Control: the same CRLF edit with no move is refused under A.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        dv = "tools/profiling/dual-venue"
        module = ROOT / "tools" / "profiling" / "dual-venue" / "DualVenueRunner.psm1"
        # adversary r13 pass on 2e553c1f, A1 its own input: the same -text !eol consent and CRLF edit with no move, and a comment-only info/attributes that
        # is rewritten to `<consent> text eol=lf` after the attribute check returns and before the hash runs (the hash read the new local row and
        # converted the edit). A5 (advisory), its own input: -Commit names a TREE id, which was read and returned as headSha.
        for label in ("adversary-r11p2-A4-head-moves-before-the-hash", "control-no-move", "adversary-r11p2-A6-head-moves-between-the-two-sources",
                      "adversary-r13-A1-info-attributes-written-after-the-check", "adversary-r13-A5-commit-is-a-tree"):
            with self.subTest(label=label):
                repo = self.tmp / f"one-revision-{label}"
                self.clone_fixture_repo(repo, self.head)

                def git(*args: str) -> bytes:
                    return subprocess.run(["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                                          check=True, capture_output=True, env=env).stdout
                git("config", "core.autocrlf", "false")
                git("config", "core.safecrlf", "false")
                attributes = repo / ".gitattributes"
                pristine = attributes.read_bytes()
                if label.startswith("adversary-r11p2-A6"):
                    commit_a = git("rev-parse", "HEAD").decode().strip()
                    table = repo / dv / "venues.json"
                    table_bytes = table.read_bytes()
                    table.write_bytes(table_bytes + b"\n")
                    git("commit", "-q", "-m", "B", "--", f"{dv}/venues.json")
                    commit_b = git("rev-parse", "HEAD").decode().strip()
                    git("update-ref", "HEAD", commit_a)
                    table.write_bytes(table_bytes)
                    trigger, call = "cat-file blob", "Resolve-DvAdmissionSources -RepoRoot $repo"
                    write_info = ""
                elif label.startswith("adversary-r13-"):
                    attributes.write_bytes(pristine + f"\n{dv}/venue-clip-consent.json -text !eol\n".encode("ascii"))
                    git("commit", "-q", "-m", "A", "--", ".gitattributes")
                    commit_a = commit_b = git("rev-parse", "HEAD").decode().strip()
                    target = repo / dv / "venue-clip-consent.json"
                    target.write_bytes(target.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
                    info = Path(git("rev-parse", "--git-path", "info/attributes").decode().strip())
                    info = info if info.is_absolute() else repo / info
                    info.parent.mkdir(parents=True, exist_ok=True)
                    info.write_bytes(b"# a comment only\n")
                    if label.startswith("adversary-r13-A1"):
                        trigger, write_info = "check-attr", str(info)
                        call = f"Get-DvCommittedFile -RepoRoot $repo -RelativePath '{dv}/venue-clip-consent.json'"
                    else:
                        trigger, write_info = "never", ""
                        tree = git("rev-parse", "HEAD^{tree}").decode().strip()
                        call = f"Get-DvCommittedFile -RepoRoot $repo -RelativePath '{dv}/venue-clip-consent.json' -Commit '{tree}'"
                        target.write_bytes(git("cat-file", "blob", f"HEAD:{dv}/venue-clip-consent.json"))
                else:
                    write_info = ""
                    attributes.write_bytes(pristine + f"\n{dv}/venue-clip-consent.json -text !eol\n".encode("ascii"))
                    git("commit", "-q", "-m", "A", "--", ".gitattributes")
                    commit_a = git("rev-parse", "HEAD").decode().strip()
                    attributes.write_bytes(pristine + f"\n{dv}/venue-clip-consent.json text eol=lf filter=audit\n".encode("ascii"))
                    git("commit", "-q", "-m", "B", "--", ".gitattributes")
                    commit_b = git("rev-parse", "HEAD").decode().strip()
                    git("update-ref", "HEAD", commit_a)
                    target = repo / dv / "venue-clip-consent.json"
                    target.write_bytes(target.read_bytes().replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
                    trigger = "never" if label == "control-no-move" else "check-attr"
                    call = f"Get-DvCommittedFile -RepoRoot $repo -RelativePath '{dv}/venue-clip-consent.json'"
                command = (f"$repo = {_q(str(repo))}; $m = Import-Module {_q(str(module))} -Force -PassThru; "
                           f"& $m {{ $script:origGit = ${{function:Invoke-DvGit}}; $script:moved = $false; $script:moveTo = '{commit_b}'; $script:trigger = '{trigger}'; "
                           f"$script:writeInfo = {_q(write_info)}; "
                           "function script:Invoke-DvGit { param([string]$RepoRoot, [string[]]$GitArgs, [hashtable]$Environment = @{}) "
                           "$r = if ($Environment.Count -gt 0) { & $script:origGit -RepoRoot $RepoRoot -GitArgs $GitArgs -Environment $Environment } else { & $script:origGit -RepoRoot $RepoRoot -GitArgs $GitArgs }; "
                           "$hit = if ($script:trigger -ceq 'cat-file blob') { ($GitArgs -ccontains 'cat-file') -and ($GitArgs -ccontains 'blob') } else { $GitArgs -ccontains $script:trigger }; "
                           "if ($hit -and -not $script:moved) { if ($script:writeInfo.Length -gt 0) { [IO.File]::WriteAllText($script:writeInfo, \"tools/profiling/dual-venue/venue-clip-consent.json text eol=lf`n\") } "
                           "else { $null = & git -C $RepoRoot update-ref HEAD $script:moveTo }; $script:moved = $true }; $r } }; "
                           f"$r = {call}; $moved = & $m {{ $script:moved }}; "
                           "Write-Output \"OK=$($r.ok) REASON=$($r.reason) HEAD=$($r.headCommit) TABLE=$($r.venueTableBlobSha) MOVED=$moved\"")
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertEqual(git("rev-parse", "HEAD").decode().strip(), commit_a if label == "control-no-move" else commit_b,
                                 "premise: the seam moved HEAD (or, in the control, did not): " + proc.stdout + proc.stderr)
                if label.startswith("adversary-r13-A1"):
                    self.assertIn(" MOVED=True", proc.stdout, "premise: the seam rewrote info/attributes after the attribute check: " + proc.stdout + proc.stderr)
                if label.startswith("adversary-r13-A5"):
                    self.assertIn("OK=False REASON=ADMISSION_SOURCE_NOT_COMMITTED ", proc.stdout, "adversary r13 A5: a tree id was read as the commit: " + proc.stdout + proc.stderr)
                elif label.startswith("adversary-r11p2-A6"):
                    table_a = git("rev-parse", f"{commit_a}:{dv}/venues.json").decode().strip()
                    self.assertIn("OK=True ", proc.stdout, proc.stdout + proc.stderr)
                    self.assertIn(f" HEAD={commit_a} ", proc.stdout, "advisory r11 pass-2 A6: headCommit is not the revision both sources were read at: " + proc.stdout)
                    self.assertIn(f" TABLE={table_a} ", proc.stdout, proc.stdout)
                else:
                    self.assertIn("OK=False REASON=ADMISSION_SOURCE_DIRTY ", proc.stdout,
                                  f"adversary r11 pass-2 A4 ({label}): a CRLF edit of a -text source was admitted: " + proc.stdout + proc.stderr)

    def test_a_committed_attributes_layer_that_disappears_after_its_check_is_still_dirty(self) -> None:
        # r16, adversary r15 pass A5 on 600d8ea2, its own input: the LF consent under `<consent> -text` as the sole root .gitattributes row, that blob
        # loose, core.autocrlf=true, no info/attributes, and a CRLF working consent. The loose blob disappears after its `cat-file -e` passed and before
        # check-attr runs: git reads a layer it lacks as absent (no -text), so autocrlf hashed the CRLF bytes to the LF blob and the edit was admitted. Every
        # committed layer is now checked again after the hash, as info/attributes is. A seam in the module's own scope wraps Invoke-DvGit and deletes the
        # blob when the info/attributes path is read (the first git after the layer loop). Controls: with no deletion the CRLF edit is dirty and the LF
        # copy is admitted. The callers (Resolve-DvAdmissionSources, so the generator and Invoke-VenueLeg.ps1) read through this one function.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        dv = "tools/profiling/dual-venue"
        consent_rel = f"{dv}/venue-clip-consent.json"
        module = ROOT / "tools" / "profiling" / "dual-venue" / "DualVenueRunner.psm1"
        for label, crlf, delete, admitted in (("adversary-600d8ea2-A5-layer-gone-after-its-check", True, True, False),
                                              ("control-no-deletion-crlf-edit", True, False, False),
                                              ("control-no-deletion-lf-copy", False, False, True)):
            with self.subTest(label=label):
                repo = self.tmp / f"layer-gone-{label}"
                self.clone_fixture_repo(repo, self.head)

                def git(*args: str) -> bytes:
                    return subprocess.run(["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                                          check=True, capture_output=True, env=env).stdout
                git("config", "core.autocrlf", "false")
                git("config", "core.safecrlf", "false")
                target = repo / dv / "venue-clip-consent.json"
                lf = target.read_bytes().replace(b"\r\n", b"\n")
                target.write_bytes(lf)
                (repo / ".gitattributes").write_bytes(f"{consent_rel} -text\n".encode("ascii"))
                git("commit", "-q", "-m", "A", "--", ".gitattributes", consent_rel)
                git("config", "core.autocrlf", "true")
                blob = git("rev-parse", "HEAD:.gitattributes").decode().strip()
                loose = repo / ".git" / "objects" / blob[:2] / blob[2:]
                self.assertTrue(loose.is_file(), "premise: the committed root .gitattributes blob is loose")
                if crlf:
                    target.write_bytes(lf.replace(b"\n", b"\r\n"))
                command = (f"$repo = {_q(str(repo))}; $m = Import-Module {_q(str(module))} -Force -PassThru; "
                           f"& $m {{ $script:origGit = ${{function:Invoke-DvGit}}; $script:deleted = $false; $script:loose = {_q(str(loose) if delete else '')}; "
                           "function script:Invoke-DvGit { param([string]$RepoRoot, [string[]]$GitArgs, [hashtable]$Environment = @{}) "
                           "if (($GitArgs -ccontains '--git-path') -and $script:loose.Length -gt 0 -and -not $script:deleted) { "
                           "Remove-Item -LiteralPath $script:loose -Force; $script:deleted = $true }; "
                           "if ($Environment.Count -gt 0) { & $script:origGit -RepoRoot $RepoRoot -GitArgs $GitArgs -Environment $Environment } else { & $script:origGit -RepoRoot $RepoRoot -GitArgs $GitArgs } } }; "
                           f"$r = Get-DvCommittedFile -RepoRoot $repo -RelativePath '{consent_rel}'; $deleted = & $m {{ $script:deleted }}; "
                           "Write-Output \"OK=$($r.ok) REASON=$($r.reason) DELETED=$deleted\"")
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn(f" DELETED={delete}", proc.stdout, "premise: the seam deleted the layer blob (or, in a control, did not): " + proc.stdout + proc.stderr)
                if delete:
                    gone = subprocess.run(["git", "-C", str(repo), "cat-file", "-e", blob], capture_output=True, env=env).returncode
                    self.assertNotEqual(gone, 0, "premise: the layer blob is no longer in the object store")
                if admitted:
                    self.assertIn("OK=True ", proc.stdout, f"{label}: an unchanged copy was refused: " + proc.stdout + proc.stderr)
                else:
                    self.assertIn("OK=False REASON=ADMISSION_SOURCE_DIRTY ", proc.stdout,
                                  f"adversary r15 pass A5 ({label}): a CRLF edit of a -text source was admitted: " + proc.stdout + proc.stderr)

    def test_an_output_folder_that_cannot_be_created_is_the_typed_refusal(self) -> None:
        # adversary r10 pass A4 on d3253915, its second (deterministic) input: -OutFile '<tmp>\occupied\reference.job.ps1' where 'occupied' is an existing
        # FILE. CreateDirectory fails having created nothing, but the session marked the folder as created before the attempt and threw the untyped
        # REFERENCE_FRAME_JOB_WRITE_FAILED. Nothing was written, so it is the typed REFERENCE_FRAME_JOB_PUBLISH_FAILED (exit 21).
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        occupied = self.tmp / "occupied-by-a-file"
        occupied.write_bytes(b"not a folder\n")
        out = occupied / "reference.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
        self.assertEqual(proc.returncode, REFUSED_EXIT, "adversary r10 A4: a folder that was never created threw untyped: " + proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_JOB_PUBLISH_FAILED", proc.stdout)
        self.assertEqual(occupied.read_bytes(), b"not a folder\n")

    def test_an_inherited_git_config_nosystem_git_cannot_read_never_breaks_a_read(self) -> None:
        # adversary pass-10 A4 on 24c6bc6d (advisory), its own input: the one inherited GIT_* value the generator kept, GIT_CONFIG_NOSYSTEM, made every git exit 128
        # ("bad boolean") when it was not a boolean, so a valid HEAD read as unresolved. No inherited GIT_* value is kept now.
        env = {**os.environ, "GIT_CONFIG_NOSYSTEM": "not-a-boolean"}
        out = self.tmp / "nosystem.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn(f"$ToolsCommit = '{self.head}'", out.read_text(encoding="utf-8"))

    def test_a_package_beside_the_canonical_validator_never_replaces_it(self) -> None:
        # adversary pass-10 A3 on 24c6bc6d, its own input: a sibling tools/gates/output_budget/ package shadowed output_budget.py on the validator's
        # `import output_budget`, so a valid committed spec was refused. The validator is now loaded from the exact file (importlib, spec_from_file_location),
        # and the gates directory is no longer put on sys.path, so no sibling of it can shadow a module the validator imports either.
        clone = self.tmp / "shadow-repo"
        self.clone_fixture_repo(clone, self.head)
        generator = clone / "tools" / "profiling" / "bachelor" / "reference-frame-runner-job.ps1"
        generator.write_bytes(GENERATOR.read_bytes())   # the generator under test, beside the validator it loads
        package = clone / "tools" / "gates" / "output_budget"
        package.mkdir()
        (package / "__init__.py").write_text("# empty package\n", encoding="ascii")
        out = self.tmp / "shadow.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(generator),
                     "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(clone), "-OutFile", str(out)])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
        calls = [line for line in GENERATOR.read_text(encoding="utf-8").splitlines() if "validate_spec(" in line and "o.load_json" in line]
        self.assertEqual(len(calls), 1, calls)
        self.assertIn("exec(compile(", calls[0])
        for loader in ("sys.path", "import output_budget", "spec_from_file_location", "exec_module", "import_module"):
            self.assertNotIn(loader, calls[0])

    def test_a_stale_bytecode_cache_beside_the_validator_never_judges_the_spec(self) -> None:
        # adversary pass-11 A1 on 34c6ac66, its class: an import loader runs __pycache__/output_budget.<tag>.pyc when the source size and mtime it records
        # match, whatever code it holds (-B only stops WRITING one), so a stale .pyc of other code judged the spec. The validator is now compiled from the
        # file's current source. The stale .pyc here holds a validator with no validate_spec (one byte changed, so the size matches), stamped with the source's
        # size and mtime; a control proves an import loader runs it.
        clone = self.tmp / "pyc-repo"
        self.clone_fixture_repo(clone, self.head)
        generator = clone / "tools" / "profiling" / "bachelor" / "reference-frame-runner-job.ps1"
        generator.write_bytes(GENERATOR.read_bytes())
        source = clone / "tools" / "gates" / "output_budget.py"
        original = source.read_bytes()
        anchor = b"def validate_spec("
        self.assertEqual(original.count(anchor), 1, "mutation anchor vanished")
        stamp = int(time.time()) - 1000
        python = _generator_python()
        source.write_bytes(original.replace(anchor, b"def validate_spe_("))
        os.utime(source, (stamp, stamp))
        subprocess.run([*python, "-c", "import importlib.util, py_compile, sys; py_compile.compile(sys.argv[1], cfile=importlib.util.cache_from_source(sys.argv[1]), "
                        "doraise=True, invalidation_mode=py_compile.PycInvalidationMode.TIMESTAMP)", str(source)], check=True, capture_output=True)
        source.write_bytes(original)
        os.utime(source, (stamp, stamp))
        control = subprocess.run([*python, "-I", "-B", "-c", "import importlib.util, sys; s = importlib.util.spec_from_file_location('ob', sys.argv[1]); "
                                  "m = importlib.util.module_from_spec(s); s.loader.exec_module(m); sys.exit(0 if hasattr(m, 'validate_spec') else 3)", str(source)],
                                 capture_output=True)
        self.assertEqual(control.returncode, 3, "control: an import loader did not run the stale .pyc, so this case proves nothing")
        out = self.tmp / "pyc.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(generator),
                     "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(clone), "-OutFile", str(out)])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)

    def test_a_git_beside_the_python_interpreter_that_cannot_honour_no_lazy_fetch_is_refused(self) -> None:
        # adversary pass-11 A2 on 34c6ac66, its own input: the Python clip resolver starts git with CreateProcess from python.exe, which searches PYTHON's own
        # directory first, so a git 2.43 beside python.exe ran the resolver's reads while both pwsh probes found a newer git on PATH. The generator runs the same
        # probe through the interpreter the resolver uses. A relocated copy of that interpreter (its runtime files and a ._pth naming its library) stands beside
        # a git.exe that is not git; PATH puts the real git's directory first, so PowerShell and .NET still find the real git.
        real_git = shutil.which("git")
        self.assertIsNotNone(real_git)
        python = _generator_python()
        info = subprocess.run([*python, "-c", "import sys; print(sys.base_prefix); print(f'python{sys.version_info[0]}{sys.version_info[1]}')"],
                              capture_output=True, text=True, check=True).stdout.splitlines()
        base, tag = Path(info[0]), info[1]
        relocated = self.tmp / "relocated-python"
        relocated.mkdir(exist_ok=True)
        for item in base.iterdir():
            if item.is_file() and (item.suffix.lower() == ".dll" or item.name.lower() == "python.exe"):
                shutil.copy2(item, relocated / item.name)
        (relocated / f"{tag}._pth").write_text(f"{base / 'Lib'}\n{base / 'DLLs'}\n", encoding="utf-8")
        shutil.copyfile(Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "findstr.exe", relocated / "git.exe")
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        env["PATH"] = str(Path(real_git).parent) + os.pathsep + str(relocated) + os.pathsep + os.environ.get("PATH", "")
        # control: the relocated interpreter is Python 3, and the git it starts is the stand-in
        control = subprocess.run([str(relocated / "python.exe"), "-c", "import subprocess, sys; print(sys.version_info[0]); "
                                  "sys.exit(subprocess.run(['git', '--no-lazy-fetch', 'version'], capture_output=True).returncode)"], capture_output=True, text=True, env=env)
        self.assertEqual(control.stdout.strip(), "3", control.stderr)
        self.assertNotEqual(control.returncode, 0, "control: the relocated interpreter started a real git, so this case proves nothing")
        found = shutil.which("python.exe", path=env["PATH"])
        self.assertIsNotNone(found)
        self.assertEqual(os.path.normcase(os.path.realpath(found)), os.path.normcase(os.path.realpath(relocated / "python.exe")), "PATH does not pick the relocated interpreter")
        out = self.tmp / "pythongit.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID,
                     "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
        self.assertEqual(proc.returncode, REFUSED_EXIT, proc.stdout + proc.stderr)
        self.assertIn("CODE=REFERENCE_FRAME_GIT_NO_LAZY_FETCH_UNSUPPORTED", proc.stdout)
        self.assertFalse(out.exists())

    def test_a_tooling_file_a_partial_clone_lacks_is_a_typed_refusal(self) -> None:
        # adversary pass-12 A1 on 5f2bb0c2, its own input: with lazy fetch off, a capture-closure blob a partial clone lacks made the closure read throw out of
        # AttrCudaArtifacts, an untyped error instead of exit 21 and a RESULT code. It is now REFERENCE_FRAME_TOOLING_BUNDLE_UNRESOLVED, and nothing is fetched.
        if subprocess.run(["git", "--no-lazy-fetch", "version"], capture_output=True).returncode != 0:
            self.skipTest("this git predates --no-lazy-fetch (2.44); the generator's refusal of such a git is pinned by the shim test")
        server_config = self.tmp / "promisor-closure-server.gitconfig"
        server_config.write_text("[uploadpack]\n\tallowFilter = true\n\tallowAnySHA1InWant = true\n", encoding="utf-8")
        clone = self.tmp / "promisor-closure-clone"
        serve = {**os.environ, "GIT_CONFIG_GLOBAL": str(server_config)}
        subprocess.run(["git", "clone", "-q", "--depth", "1", "--single-branch", "--filter=blob:none", "--no-checkout", ROOT.as_uri(), str(clone)], check=True, env=serve)
        if _git("rev-parse", "HEAD", cwd=clone).decode().strip() != self.head:
            self.skipTest("the shallow clone's HEAD is not this checkout's HEAD")
        missing_rel = "tools/profiling/gui-smoke-length-gate.ps1"
        subprocess.run(["git", "-C", str(clone), "sparse-checkout", "set", "--no-cone", "/tools/", f"!/{missing_rel}"], check=True, env=serve)
        subprocess.run(["git", "-C", str(clone), "checkout", "-q", self.head], check=True, env=serve)
        subprocess.run(["git", "-C", str(clone), "update-ref", "refs/remotes/fork/master", self.head], check=True)
        missing_blob = _git("rev-parse", f"HEAD:{missing_rel}", cwd=clone).decode().strip()

        def missing_blob_present() -> bool:
            return subprocess.run(["git", "--no-lazy-fetch", "-C", str(clone), "cat-file", "-e", missing_blob], capture_output=True).returncode == 0
        if missing_blob_present():
            self.skipTest("the clone already holds the closure blob: this git did not make a partial clone")
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        out = self.tmp / "promisor-closure.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID,
                     "-RepoRoot", str(clone), "-OutFile", str(out)], env=env)
        self.assertEqual(proc.returncode, REFUSED_EXIT, proc.stdout + proc.stderr)
        self.assertIn("CODE=REFERENCE_FRAME_TOOLING_BUNDLE_UNRESOLVED", proc.stdout)
        self.assertFalse(out.exists())
        self.assertFalse(missing_blob_present(), "a git started by the generator fetched the missing closure blob")
        # adversary pass-16 A4 on e538cbe1, its own input: the shared cat-file launcher (AttrCudaArtifacts.psm1) starts git with the generator's own stderr, so
        # git's diagnostic for the missing blob reached the caller's console while the run held the git environment. The generator now runs in a child process
        # of its own whose streams it reads; nothing but the typed RESULT line reaches the caller.
        self.assertEqual(proc.stderr, "", "a diagnostic of a process the generator started reached the caller")

    def test_every_process_the_generator_starts_and_every_tooling_read_is_inside_a_try_with_a_catch(self) -> None:
        # adversary pass-12 A2 on 5f2bb0c2, its class: with $ErrorActionPreference = 'Stop', a native program that cannot START throws instead of setting an exit
        # code, so the validator's launch (and the resolver's, the python probe's, git's) left the generator untyped. Every native launch (&) and every module
        # call that reads tooling from git is now inside a try with a catch that refuses typed. Checked over the generator's whole AST (the emitted job is text
        # there, not commands), so a new launch site outside a try reds this test.
        # adversary pass-13 A4 on c13b81b9, its own input and its class: the census counted commands only, so [IO.File]::ReadAllBytes of a bundle temp file (a
        # .NET method call) sat outside a catch, and a second process holding that file made the generator fail untyped. The census now covers every file read
        # the generator itself makes: the [IO.File] read and open methods, Resolve-Path, Get-Content, Import-Module and the module-source reader.
        command = ("$ast = [System.Management.Automation.Language.Parser]::ParseFile(" + _q(str(GENERATOR)) + ", [ref]$null, [ref]$null); "
                   "$reads = @('Resolve-AttrCudaSmokeRunnerClosure', 'Resolve-AttrCudaCommittedBlobId', 'Save-AttrCudaCommittedBlobBytes', "
                   "'Resolve-Path', 'Get-Content', 'Import-Module', 'Get-AttrCudaEmbeddedFunctionSource', 'Resolve-DvAdmissionSources'); "
                   # adversary pass-14 A8 on 9a632fbb: a static [Diagnostics.Process]::Start is a launch too, and Resolve-DvAdmissionSources reads the consent
                   # and venue-table files (two [IO.File]::ReadAllText calls under -OfflineTestMode)
                   "$fileReads = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.InvokeMemberExpressionAst] -and $n.Static -and "
                   "$n.Expression -is [System.Management.Automation.Language.TypeExpressionAst] -and $n.Member -is [System.Management.Automation.Language.StringConstantExpressionAst] -and "
                   "((@('IO.File', 'System.IO.File') -contains $n.Expression.TypeName.FullName -and ($n.Member.Value -like 'Read*' -or $n.Member.Value -like 'Open*')) -or "
                   "(@('Diagnostics.Process', 'System.Diagnostics.Process') -contains $n.Expression.TypeName.FullName -and $n.Member.Value -ceq 'Start')) }, $true)); "
                   "foreach ($c in @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true)) + $fileReads) { "
                   "$native = $c -is [System.Management.Automation.Language.InvokeMemberExpressionAst] -or $c.InvocationOperator -eq [System.Management.Automation.Language.TokenKind]::Ampersand; "
                   "if (-not $native -and $reads -notcontains $c.GetCommandName()) { continue }; "
                   "$guarded = $false; $p = $c.Parent; "
                   "while ($null -ne $p) { if ($p -is [System.Management.Automation.Language.TryStatementAst] -and $p.CatchClauses.Count -gt 0) { $guarded = $true; break }; $p = $p.Parent }; "
                   "Write-Output ('SITE ' + $c.Extent.StartLineNumber + ' ' + $guarded) }")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        sites = [line.split() for line in proc.stdout.splitlines() if line.startswith("SITE ")]
        # 6 launches, 4 git tooling reads, 2 module imports, 3 Resolve-Path, 2 module-source reads and 3 [IO.File] reads on c13b81b9
        self.assertGreaterEqual(len(sites), 20, proc.stdout)
        unguarded = [line for _, line, guarded in sites if guarded != "True"]
        self.assertEqual(unguarded, [], f"generator lines that start a process or read tooling outside a try with a catch: {unguarded}")

    def test_running_the_generator_in_a_session_leaves_that_sessions_git_environment_as_it_was(self) -> None:
        # adversary pass-12 A4 on 5f2bb0c2, its own input: run with & in a session, the generator set that process's git environment and left it changed
        # (GIT_OPTIONAL_LOCKS=0 and the rest) after a typed refusal. The caller's GIT_* variables are now recorded first and put back in a finally, on every way out.
        repo_root_missing = self.tmp / "no-such-repo-root"
        for label, extra in (("adversary-A4-typed-refusal", "-GpuPlaybackRecon OFF"), ("emitted", ""), ("untyped-error", "")):
            with self.subTest(label=label):
                out = self.tmp / f"session-env-{label}.job.ps1"
                repo = _q(str(repo_root_missing if label == "untyped-error" else self.repo))
                command = ("$env:GIT_OPTIONAL_LOCKS = '1'; $env:GIT_TRACE2_EVENT = '0'; $env:GIT_CONFIG_NOSYSTEM = 'true'; $env:GIT_PAGER = 'cat'; "
                           "$snap = { @(Get-ChildItem Env: | Where-Object { $_.Name -like 'GIT_*' } | Sort-Object Name | ForEach-Object { $_.Name + '=' + $_.Value }) -join ';' }; "
                           "$before = & $snap; $code = 'none'; "
                           f"try {{ & {_q(str(GENERATOR))} -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {repo} -OutFile {_q(str(out))} {extra} | Out-Null; $code = $LASTEXITCODE }} "
                           "catch { $code = 'threw' }; $after = & $snap; "
                           "Write-Output \"CODE=$code\"; Write-Output \"BEFORE=$before\"; Write-Output \"AFTER=$after\"")
                env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                lines = {line.split("=", 1)[0]: line.split("=", 1)[1] for line in proc.stdout.splitlines() if line.startswith(("CODE=", "BEFORE=", "AFTER="))}
                expected_code = {"adversary-A4-typed-refusal": "21", "emitted": "0", "untyped-error": "threw"}[label]
                self.assertEqual(lines.get("CODE"), expected_code, proc.stdout + proc.stderr)
                self.assertIn("GIT_OPTIONAL_LOCKS=1", lines["BEFORE"])
                self.assertEqual(lines["AFTER"], lines["BEFORE"], "the generator left the caller's git environment changed")

    def _runspace_generator(self, variable: str, out: Path, *extra: tuple[str, str]) -> str:
        """PowerShell text that starts the generator in a NEW RUNSPACE of the calling pwsh process (one process environment, as two runs in one hub session
        share it), as $<variable> (the PowerShell) and $<variable>Handle (its async result)."""
        parameters = [("SourceCommit", self.head), ("BuildManifestSha256", MANIFEST_SHA), ("ClipId", CLIP_ID), ("RepoRoot", str(self.repo)), ("OutFile", str(out)), *extra]
        adds = "".join(f".AddParameter({_q(name)}, {_q(value)})" for name, value in parameters)
        return (f"${variable} = [powershell]::Create(); [void]${variable}.AddCommand({_q(str(GENERATOR))}){adds}; "
                f"${variable}Handle = ${variable}.BeginInvoke(); ")

    def test_a_second_generator_run_in_the_same_process_never_sees_or_restores_another_runs_git_environment(self) -> None:
        # adversary pass-13 A1 on c13b81b9, its own input and its class: two generator runs in two runspaces of ONE process share that process's environment.
        # B snapshotted after A scrubbed; A then restored the caller's GIT_TRACE while B's git still ran (B's git appended to the trace file), and B finally put
        # its scrubbed snapshot back over the caller's values. A generator run now holds a per-process lock from its snapshot to its restore, so a second run in
        # the same process starts its snapshot only after the first has put the caller's environment back.
        # r7 (adversary pass-16 A3 on e538cbe1 and pass-15 A2 on 5a263262, the class): a lock only ORDERED the runs; while one held it, the process environment
        # every runspace reads was the scrubbed one (an observer of A's result object saw B's GIT_OPTIONAL_LOCKS=0), and a peer runspace's GIT_DIR written mid-run
        # steered the run's reads. The generator now runs in a child process of its own and never writes the calling process's environment at all.
        # "sampled": the main thread samples the process environment the whole time two runs work in two runspaces, and sets a peer's GIT_DIR (a directory that
        # is no repository) right after both start: no sample ever differs from the caller's values, and both runs still finish as they would alone.
        trace = self.tmp / "same-process-sampled-trace.txt"
        peer_git_dir = self.tmp / "same-process-peer-git-dir-not-a-repository"
        peer_git_dir.mkdir(exist_ok=True)
        out_a = self.tmp / "same-process-sampled-a.job.ps1"
        out_b = self.tmp / "same-process-sampled-b.job.ps1"
        command = (f"$env:GIT_TRACE = {_q(str(trace))}; $env:GIT_OPTIONAL_LOCKS = '1'; $samples = 0; $changed = 0; "
                   + self._runspace_generator("a", out_a, ("GpuPlaybackRecon", "OFF")) + self._runspace_generator("b", out_b) +
                   f"$env:GIT_DIR = {_q(str(peer_git_dir))}; "
                   "while (-not ($aHandle.IsCompleted -and $bHandle.IsCompleted)) { $samples++; "
                   f"if ($env:GIT_TRACE -cne {_q(str(trace))} -or $env:GIT_OPTIONAL_LOCKS -cne '1' -or $env:GIT_DIR -cne {_q(str(peer_git_dir))}) {{ $changed++ }}; "
                   "[System.Threading.Thread]::Sleep(5) }; "
                   "$aOut = @(try { $a.EndInvoke($aHandle) | ForEach-Object { [string]$_ } } catch { 'THREW' }); "
                   "$bOut = @(try { $b.EndInvoke($bHandle) | ForEach-Object { [string]$_ } } catch { 'THREW' }); "
                   "Write-Output ('A_REFUSED=' + (@($aOut | Where-Object { $_ -ceq 'RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GPU_PLAYBACK_RECON_INVALID' }).Count -eq 1)); "
                   "Write-Output ('B_EMITTED=' + (@($bOut | Where-Object { $_ -like 'RESULT=REFERENCE_FRAME_JOB_EMITTED*' }).Count -eq 1)); "
                   "Write-Output \"SAMPLES=$samples\"; Write-Output \"CHANGED=$changed\"; Write-Output \"AFTER_TRACE=$env:GIT_TRACE\"")
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env, timeout=600)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        lines = {line.split("=", 1)[0]: line.split("=", 1)[1] for line in proc.stdout.splitlines() if "=" in line and line.split("=", 1)[0].isupper()}
        self.assertEqual((lines.get("A_REFUSED"), lines.get("B_EMITTED")), ("True", "True"), proc.stdout + proc.stderr)
        self.assertGreater(int(lines.get("SAMPLES", "0")), 0, proc.stdout)
        self.assertEqual(lines.get("CHANGED"), "0", "the calling process's git environment changed while generator runs worked in it")
        self.assertEqual(lines.get("AFTER_TRACE"), str(trace), "the caller's GIT_TRACE was not put back")
        self.assertFalse(trace.exists(), "a git started by the generator wrote the caller's GIT_TRACE target")
        # "adversary-A1-concurrent": the finding's own input without its pause (A refuses on -GpuPlaybackRecon OFF while B emits, both in one process); whatever
        # the interleaving, no git writes the trace and the caller's value is back at the end.
        trace2 = self.tmp / "same-process-concurrent-trace.txt"
        out_a = self.tmp / "same-process-concurrent-a.job.ps1"
        out_b = self.tmp / "same-process-concurrent-b.job.ps1"
        command = (f"$env:GIT_TRACE = {_q(str(trace2))}; "
                   + self._runspace_generator("a", out_a, ("GpuPlaybackRecon", "OFF")) + self._runspace_generator("b", out_b) +
                   "$aDone = $aHandle.AsyncWaitHandle.WaitOne(300000); $bDone = $bHandle.AsyncWaitHandle.WaitOne(300000); "
                   "$aOut = @(try { $a.EndInvoke($aHandle) | ForEach-Object { [string]$_ } } catch { 'THREW' }); "
                   "$bOut = @(try { $b.EndInvoke($bHandle) | ForEach-Object { [string]$_ } } catch { 'THREW' }); "
                   "Write-Output ('A_REFUSED=' + (@($aOut | Where-Object { $_ -ceq 'RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GPU_PLAYBACK_RECON_INVALID' }).Count -eq 1)); "
                   "Write-Output ('B_EMITTED=' + (@($bOut | Where-Object { $_ -like 'RESULT=REFERENCE_FRAME_JOB_EMITTED*' }).Count -eq 1)); "
                   "Write-Output \"DONE=$aDone,$bDone\"; Write-Output \"AFTER_TRACE=$env:GIT_TRACE\"")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env, timeout=600)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        lines = {line.split("=", 1)[0]: line.split("=", 1)[1] for line in proc.stdout.splitlines() if "=" in line and line.split("=", 1)[0].isupper()}
        self.assertEqual((lines.get("A_REFUSED"), lines.get("B_EMITTED"), lines.get("DONE")), ("True", "True", "True,True"), proc.stdout + proc.stderr)
        self.assertEqual(lines.get("AFTER_TRACE"), str(trace2), "the caller's GIT_TRACE was not put back")
        self.assertFalse(trace2.exists(), "a git started by one of the two runs wrote the caller's GIT_TRACE target")

    def test_no_output_reaches_the_callers_pipeline_while_the_generator_holds_the_git_environment(self) -> None:
        # adversary pass-14 A1 on 9a632fbb, its own input and its class: the generator wrote its RESULT line (and its result object) to the caller's pipeline while
        # it still held the per-process lock, so a ForEach-Object that started a second run in another runspace and waited for it deadlocked (B waited for the
        # lock, A could not reach its release while the callback waited). r7: the run is a child process of its own and the caller's process holds no lock at all
        # (the probe below still finds that lock name free for every object), and a second run started from the RESULT line finishes while the callback waits.
        probe = ("{ $m = [System.Threading.Mutex]::new($false, 'Local\\MLVApp.ReferenceFrameGenerator.GitEnvironment.' + $PID); "
                 "try { $got = $m.WaitOne(0) } catch [System.Threading.AbandonedMutexException] { $got = $true }; if ($got) { $m.ReleaseMutex() }; $m.Dispose(); $got }")
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        # adversary pass-15 A1 on 5a263262, its related input: with -Verbose and the verbose stream merged into the output (4>&1), the module imports' verbose
        # records reached the caller's pipeline under the lock. The generator pins every preference of the other streams off in its own scope.
        # adversary pass-16 A1 on e538cbe1, its own input: a caller's $PSDefaultParameterValues bound -Verbose on the generator's own Import-Module calls, so
        # their verbose records still reached the merged pipeline under the lock. And pass-16 A3: every object the caller receives sees the caller's own git
        # environment (GIT_OPTIONAL_LOCKS stays the caller's '1'), never a scrubbed one.
        for label, pre, extra in (("adversary-A1-emitted", "", ""), ("typed-refusal", "", "-GpuPlaybackRecon OFF"),
                                  ("adversary-pass15-A1-verbose-merged", "", "-Verbose 4>&1"), ("every-stream-merged", "", "-Verbose -Debug *>&1"),
                                  ("adversary-pass16-A1-import-verbose-default", "$PSDefaultParameterValues['Import-Module:Verbose'] = $true; ", "4>&1"),
                                  ("every-default-every-stream", "$PSDefaultParameterValues['*:Verbose'] = $true; $PSDefaultParameterValues['*:Debug'] = $true; ", "*>&1")):
            with self.subTest(label=label):
                trace = self.tmp / f"pipeline-lock-trace-{label}.txt"
                out = self.tmp / f"pipeline-lock-{label}.job.ps1"
                out_b = self.tmp / f"pipeline-lock-second-{label}.job.ps1"
                command = (f"{pre}$env:GIT_TRACE = {_q(str(trace))}; $env:GIT_OPTIONAL_LOCKS = '1'; $probeText = {_q(probe[2:-2])}; $held = 0; $objects = 0; "
                           "$started = $false; $secondDone = 'none'; "
                           f"& {_q(str(GENERATOR))} -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} "
                           f"-OutFile {_q(str(out))} {extra} | ForEach-Object {{ $objects++; "
                           "if ($env:GIT_OPTIONAL_LOCKS -cne '1') { $held++ }; "
                           "$r = [powershell]::Create(); [void]$r.AddScript($probeText); if (-not [bool](@($r.Invoke())[0])) { $held++ }; $r.Dispose(); "
                           "if ([string]$_ -like 'RESULT=*') { "
                           + self._runspace_generator("b", out_b) +
                           "$started = $true; $secondDone = $bHandle.AsyncWaitHandle.WaitOne(120000) } }; "
                           "if ($started) { [void]$bHandle.AsyncWaitHandle.WaitOne(300000) }; "
                           "Write-Output \"OBJECTS=$objects\"; Write-Output \"HELD=$held\"; Write-Output \"SECOND_DONE=$secondDone\"; Write-Output \"AFTER_TRACE=$env:GIT_TRACE\"")
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env, timeout=900)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                lines = {line.split("=", 1)[0]: line.split("=", 1)[1] for line in proc.stdout.splitlines() if "=" in line and line.split("=", 1)[0].isupper()}
                self.assertNotEqual(lines.get("OBJECTS"), "0", proc.stdout + proc.stderr)
                self.assertEqual(lines.get("HELD"), "0", "the caller's pipeline received output while the generator held the git environment")
                self.assertEqual(lines.get("SECOND_DONE"), "True", "a second run started from the RESULT line could not finish while the caller waited for it")
                self.assertEqual(lines.get("AFTER_TRACE"), str(trace))
                self.assertFalse(trace.exists(), "a git started by one of the runs wrote the caller's GIT_TRACE target")

    def test_a_callers_function_shadowing_a_command_the_generator_runs_is_never_called_so_no_run_is_re_entered(self) -> None:
        # adversary pass-14 A1 on 9a632fbb, its second input: a mutex is recursive, so a call back into the generator ON THE SAME THREAD while a run holds the git
        # environment (here: a caller's global function that shadows a command the generator runs) re-acquired it and snapshotted the first run's SCRUBBED values as
        # "the caller's". r6 refused the nested run, typed; adversary pass-16 A2 on e538cbe1, the same input: that refusal line itself reached the caller while the
        # outer run still held the scrubbed environment. r7: the generator runs in a child process of its own (no profile, none of the caller's functions,
        # aliases or defaults), so the caller's Test-Path is never called, nothing is re-entered, and the outer run emits.
        trace = self.tmp / "reentry-trace.txt"
        out = self.tmp / "reentry-outer.job.ps1"
        nested_out = self.tmp / "reentry-nested.job.ps1"
        call = (f"& {_q(str(GENERATOR))} -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} -OutFile ")
        command = (f"$env:GIT_TRACE = {_q(str(trace))}; $global:depth = 0; $global:nested = @(); "
                   "function global:Test-Path { param([string]$LiteralPath, [string]$PathType) "
                   "if ($global:depth -eq 0 -and $LiteralPath -like '*output_budget.py') { $global:depth = 1; "
                   f"$global:nested = @({call}{_q(str(nested_out))} | ForEach-Object {{ [string]$_ }}) }}; "
                   "if ($PathType) { Microsoft.PowerShell.Management\\Test-Path -LiteralPath $LiteralPath -PathType $PathType } else { Microsoft.PowerShell.Management\\Test-Path -LiteralPath $LiteralPath } }; "
                   f"$outer = @({call}{_q(str(out))} | ForEach-Object {{ [string]$_ }}); "
                   "Write-Output ('NESTED=' + ($global:nested -join '|')); Write-Output ('OUTER_EMITTED=' + (@($outer | Where-Object { $_ -like 'RESULT=REFERENCE_FRAME_JOB_EMITTED*' }).Count -eq 1)); "
                   "Write-Output \"AFTER_TRACE=$env:GIT_TRACE\"")
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env, timeout=600)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        lines = {line.split("=", 1)[0]: line.split("=", 1)[1] for line in proc.stdout.splitlines() if "=" in line and line.split("=", 1)[0].isupper()}
        self.assertEqual(lines.get("NESTED"), "", "the caller's Test-Path function ran inside the generator and re-entered it")
        self.assertFalse(nested_out.exists())
        self.assertEqual(lines.get("OUTER_EMITTED"), "True", proc.stdout + proc.stderr)
        self.assertEqual(lines.get("AFTER_TRACE"), str(trace))
        self.assertFalse(trace.exists(), "a git started by the generator wrote the caller's GIT_TRACE target")

    def test_no_function_alias_or_default_of_the_callers_session_runs_in_the_generator(self) -> None:
        # adversary pass-15 A1 on 5a263262, its class: every `& git` of the generator (and of the modules it imports) resolved a caller's global `git` function or
        # alias before git.exe, so the caller's code ran INSIDE the held lock. r6 refused such a session; adversary pass-16 A1/A2 on e538cbe1 found the same class
        # through other names (a default bound on Import-Module, a shadowed Test-Path). r7: the generator runs in a child process of its own, started with no
        # profile, and the part that runs in the caller's session starts it through .NET alone (no command lookup), so no function, alias or default of the
        # caller's session is ever reached: each one here counts its calls, and the run emits the same job and result object it would emit without them.
        shadowed = ("git", "git.exe", "python.exe", "py.exe", "Get-Command", "Join-Path", "Test-Path", "Resolve-Path", "Import-Module", "Write-Output",
                    "ConvertFrom-Json", "ConvertTo-Json", "Select-Object", "Split-Path", "New-Item", "Remove-Item", "Get-Content", "Out-Null")
        functions = "".join(f"function global:{name} {{ $global:called++ }}; " for name in shadowed)
        for label, definition in (("adversary-pass15-A1-functions", functions),
                                  ("aliases-and-defaults", "function global:Shadow-Called { $global:called++ }; "
                                   + "".join(f"Set-Alias -Name {name} -Value Shadow-Called -Scope Global; " for name in ("git", "python.exe", "py.exe", "Join-Path", "Test-Path"))
                                   + "$PSDefaultParameterValues['*:Verbose'] = $true; $PSDefaultParameterValues['*:ErrorAction'] = 'Stop'; ")):
            with self.subTest(label=label):
                out = self.tmp / f"session-shadow-{label}.job.ps1"
                command = (f"$global:called = 0; {definition}$lines = @(& {_q(str(GENERATOR))} -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} "
                           f"-RepoRoot {_q(str(self.repo))} -OutFile {_q(str(out))} *>&1); $code = $LASTEXITCODE; $calls = $global:called; "
                           "$objects = @(foreach ($line in $lines) { if ($line -isnot [string]) { $line } }); "
                           "$text = @(foreach ($line in $lines) { if ($line -is [string]) { $line } }); "
                           "[Console]::Out.WriteLine(\"CODE=$code\"); [Console]::Out.WriteLine(\"CALLS=$calls\"); [Console]::Out.WriteLine(\"RECORDS=$($lines.Count)\"); "
                           "[Console]::Out.WriteLine(\"OBJECTS=$($objects.Count)\"); "
                           "if ($objects.Count -eq 1) { $o = $objects[0]; [Console]::Out.WriteLine(\"OBJ_JOBFILE=$($o.jobFile)\"); "
                           "[Console]::Out.WriteLine(\"OBJ_STARTFRAME_INT=$($o.startFrame -is [int])\"); [Console]::Out.WriteLine(\"OBJ_FILES=$(@($o.files).Count)\"); "
                           "[Console]::Out.WriteLine(\"OBJ_FILE0=$(@($o.files)[0].name)\"); [Console]::Out.WriteLine(\"OBJ_JOBID=$($o.jobId)\") }; "
                           "foreach ($t in $text) { [Console]::Out.WriteLine($t) }")
                env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                lines = {line.split("=", 1)[0]: line.split("=", 1)[1] for line in proc.stdout.splitlines() if "=" in line and line.split("=", 1)[0].isupper()}
                self.assertEqual(lines.get("CALLS"), "0", "a function or alias of the caller's session ran inside the generator: " + proc.stdout + proc.stderr)
                self.assertEqual(lines.get("CODE"), "0", proc.stdout + proc.stderr)
                # exactly the RESULT line and the result object: no record of any other stream reached the caller, whatever its defaults
                self.assertEqual((lines.get("RECORDS"), lines.get("OBJECTS")), ("2", "1"), proc.stdout + proc.stderr)
                self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
                self.assertIn(f" JOB={out}", proc.stdout)
                self.assertEqual(lines.get("OBJ_JOBFILE"), str(out))
                self.assertEqual((lines.get("OBJ_STARTFRAME_INT"), lines.get("OBJ_FILES"), lines.get("OBJ_FILE0")), ("True", "2", "capture-reference-frame.ps1"), proc.stdout)
                self.assertIn(f"$JobId = '{lines.get('OBJ_JOBID')}'", out.read_text(encoding="utf-8"))

    def test_the_isolated_run_keeps_the_public_contract_of_an_in_process_run(self) -> None:
        # adversary pass-17 on 5cdbc92f, the isolation's own contract, each case its finding's own input:
        # A1: a direct CLI run with the child marker set (to anything) still prints the public RESULT line and exits 0;
        # A2: a relative -RepoRoot resolves from the caller's PowerShell location, not the process working directory;
        # A3: a caller's $PSDefaultParameterValues for the generator's own parameters is refused, typed, never forwarded as if the caller had passed it.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        out = self.tmp / "contract-a1-marker.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(out)],
                    env={**env, "MLVAPP_REFERENCE_FRAME_GENERATOR_CHILD": "1"})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, "adversary pass-17 A1: a public run with the marker set printed no RESULT line")
        self.assertTrue(out.exists())
        out = self.tmp / "contract-a2-relative.job.ps1"
        command = (f"Push-Location -LiteralPath {_q(str(self.repo / 'tools'))}; "
                   f"$lines = @(& {_q(str(GENERATOR))} -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot '..' -OutFile {_q(str(out))}); "
                   "Write-Output \"CODE=$LASTEXITCODE\"; $lines | ForEach-Object { [string]$_ }")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("CODE=0", proc.stdout, "adversary pass-17 A2: a relative -RepoRoot did not resolve from the caller's location: " + proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
        for label, defaults in (("adversary-pass17-A3", "$PSDefaultParameterValues['*:GpuPlaybackRecon'] = 'on'; $PSDefaultParameterValues['*:Seconds'] = 3600; "),
                                ("by-script-name", "$PSDefaultParameterValues['reference-frame-runner-*.ps1:AgentRoot'] = 'C:\\elsewhere'; ")):
            with self.subTest(label=label):
                out = self.tmp / f"contract-{label}.job.ps1"
                command = (f"{defaults}$lines = @(& {_q(str(GENERATOR))} -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} "
                           f"-RepoRoot {_q(str(self.repo))} -OutFile {_q(str(out))}); Write-Output \"CODE=$LASTEXITCODE\"; $lines | ForEach-Object {{ [string]$_ }}")
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn(f"CODE={REFUSED_EXIT}", proc.stdout, proc.stdout + proc.stderr)
                self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_CALLER_PARAMETER_DEFAULTS", proc.stdout)
                self.assertFalse(out.exists())

    def test_a_generator_file_replaced_before_its_child_starts_is_a_typed_refusal(self) -> None:
        # adversary pass-17 A5 on 5cdbc92f, its own input: the generator file was replaced (with the base generator) after the caller's session loaded it and
        # before the child started, so the child ran other code, and the session threw untyped. The child now runs as the child only when the marker carries
        # the sha256 of the text the session LOADED and its own loaded text has that hash, and the session accepts only an emitted record that names that hash:
        # anything else is the typed refusal REFERENCE_FRAME_GENERATOR_CHANGED.
        clone = self.tmp / "replaced-generator-clone"
        if not clone.exists():
            _GeneratorCase.clone_fixture_repo(clone, self.head)
        generator = clone / "tools" / "profiling" / "bachelor" / "reference-frame-runner-job.ps1"
        generator.write_bytes(GENERATOR.read_bytes())  # the generator under test, whatever the clone's commit holds
        base_text = _git("show", "e538cbe13aa279c761323d2d0f3d0fdf6472a366:tools/profiling/bachelor/reference-frame-runner-job.ps1")
        out = self.tmp / "replaced-generator.job.ps1"
        # A line breakpoint (a test-harness hook, with an action and no break) on the session's own Process.Start line replaces the file exactly between the
        # session's load and the child's start; the child then reads the replacement.
        start_line = next(number for number, line in enumerate(generator.read_text(encoding="utf-8").splitlines(), 1)
                          if "[System.Diagnostics.Process]::Start($childStart)" in line)
        base_copy = self.tmp / "replaced-generator-base.ps1.bytes"
        base_copy.write_bytes(base_text)
        command = (f"$global:target = {_q(str(generator))}; $global:bytes = [IO.File]::ReadAllBytes({_q(str(base_copy))}); $global:replaced = $false; "
                   f"$null = Set-PSBreakpoint -Script $global:target -Line {start_line} -Action {{ if (-not $global:replaced) {{ [IO.File]::WriteAllBytes($global:target, $global:bytes); $global:replaced = $true }} }}; "
                   f"$lines = @(try {{ & $global:target -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(clone))} -OutFile {_q(str(out))} "
                   "| ForEach-Object { [string]$_ } } catch { 'THREW ' + $_.Exception.Message }); "
                   "Write-Output \"REPLACED=$global:replaced\"; $lines")
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("REPLACED=True", proc.stdout, "control: no child process was seen, so this case proves nothing: " + proc.stdout + proc.stderr)
        self.assertEqual(generator.read_bytes(), base_text)
        self.assertNotIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, "the session forwarded a result its child's other code produced")
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHANGED", proc.stdout, proc.stdout + proc.stderr)
        # adversary pass-18 A1 on 64279fce, the same input: the other code wrote the requested job before the refusal. The child now writes to a staging path
        # the session chose, and only a verified record moves it to -OutFile.
        self.assertFalse(out.exists(), "adversary pass-18 A1: a changed generator wrote the requested job")

    def test_the_isolated_session_reads_defaults_as_the_binder_does_and_a_child_that_cannot_start_is_refused_typed(self) -> None:
        # adversary pass-18 on 64279fce, each case its finding's own input: A2, a default keyed by an ALIAS of the generator binds and must be refused; A3, a
        # dictionary whose Disabled value is any true value (1) binds nothing and must not be refused; A5, a child that cannot start (the caller's location
        # removed just before Process.Start, by a line-breakpoint action on that line) is a typed refusal, never an untyped throw.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        call = f"-SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} -OutFile "
        start_line = next(number for number, line in enumerate(GENERATOR.read_text(encoding="utf-8").splitlines(), 1)
                          if "[System.Diagnostics.Process]::Start($childStart)" in line)
        gone = self.tmp / "location-removed-before-start"
        for label, pre, invoke, code in (
                ("adversary-pass18-A2-alias", f"Set-Alias -Name rf -Value {_q(str(GENERATOR))}; $PSDefaultParameterValues['rf:Seconds'] = 45; ", "rf", "REFERENCE_FRAME_CALLER_PARAMETER_DEFAULTS"),
                ("adversary-pass18-A3-disabled", "$PSDefaultParameterValues['*:Seconds'] = 45; $PSDefaultParameterValues['Disabled'] = 1; ", f"& {_q(str(GENERATOR))}", ""),
                ("adversary-pass18-A5-unstartable", f"[void][IO.Directory]::CreateDirectory({_q(str(gone))}); Set-Location -LiteralPath {_q(str(gone))}; "
                 f"$null = Set-PSBreakpoint -Script {_q(str(GENERATOR))} -Line {start_line} -Action {{ [IO.Directory]::Delete({_q(str(gone))}) }}; ",
                 f"& {_q(str(GENERATOR))}", "REFERENCE_FRAME_GENERATOR_CHILD_UNSTARTABLE")):
            with self.subTest(label=label):
                out = self.tmp / f"defaults-{label}.job.ps1"
                command = (f"{pre}$lines = @(try {{ {invoke} {call}{_q(str(out))} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                           "Write-Output \"CODE=$LASTEXITCODE\"; $lines")
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertNotIn("THREW", proc.stdout, proc.stdout + proc.stderr)
                if code:
                    self.assertIn(f"RESULT=REFERENCE_FRAME_JOB_REFUSED CODE={code}", proc.stdout, proc.stdout + proc.stderr)
                    self.assertIn(f"CODE={REFUSED_EXIT}", proc.stdout)
                    self.assertFalse(out.exists())
                else:
                    self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, proc.stdout + proc.stderr)
                    self.assertIn("$Seconds = 30", out.read_text(encoding="utf-8"), "a disabled default reached the job")

    def test_a_default_that_changes_the_dictionary_while_it_binds_is_still_refused(self) -> None:
        # adversary pass-19 A1 on 5c25bcdb, its own input and its class: a default whose value is a script block runs while the binder binds it, and can change
        # the dictionary there, so a scan of the dictionary afterwards no longer sees the default that was bound (Seconds=3600 reached the job). The session reads
        # what the binder bound; each case below binds Seconds from such a default and leaves a dictionary that shows nothing to refuse.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        call = f"-SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} -OutFile "
        for label, pre in (("adversary-pass19-A1-disables-the-dictionary", "$PSDefaultParameterValues['*:Seconds'] = { $PSDefaultParameterValues['Disabled'] = 1; 3600 }; "),
                           ("removes-its-own-key", "$PSDefaultParameterValues['*:Seconds'] = { $PSDefaultParameterValues.Remove('*:Seconds'); 3600 }; "),
                           ("replaces-the-dictionary", "$PSDefaultParameterValues['*:Seconds'] = { $global:PSDefaultParameterValues = @{}; 3600 }; ")):
            with self.subTest(label=label):
                out = self.tmp / f"binder-{label}.job.ps1"
                command = (f"{pre}$lines = @(try {{ & {_q(str(GENERATOR))} {call}{_q(str(out))} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                           "Write-Output \"CODE=$LASTEXITCODE\"; $lines")
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertNotIn("THREW", proc.stdout, proc.stdout + proc.stderr)
                self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_CALLER_PARAMETER_DEFAULTS", proc.stdout,
                              "a default the binder bound was forwarded as if the caller had typed it: " + proc.stdout + proc.stderr)
                self.assertIn(f"CODE={REFUSED_EXIT}", proc.stdout)
                self.assertFalse(out.exists())

    def _staging_files(self, folder: Path) -> list[str]:
        return sorted(path.name for path in folder.iterdir() if path.name.endswith(".staging"))

    def test_the_job_written_is_the_verified_record_whatever_happens_in_its_folder_after_the_child_exits(self) -> None:
        # adversary pass-19 A2 on 5c25bcdb: a staging file truncated after the child exited and before the session's rename was published under the child's
        # verified identity. r8 first verified the published bytes after the rename (cd967270), and adversary pass-20 on that head found the staging file itself
        # was the defect: A2, its own input, the rename replaced a previous job ('previous job\n') with the truncated stage before verification, and the refusal
        # then deleted it; A4, its own input, a reader holding the staging file (FileShare.Read) kept the rename and the delete out, so the run refused and the
        # staging job stayed. The child now writes no file of the caller's (its -OutFile is the null device) and the session writes the verified record's bytes.
        # A line breakpoint (a test-harness hook, action only) on the line where the session starts deciding, after the child exited, truncates (A2) or holds
        # open (A4) every file in the job's folder other than -OutFile; the job written is the generator's own job, and nothing else is left in the folder.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        call = f"-SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} -OutFile "
        decide_line = next(number for number, line in enumerate(GENERATOR.read_text(encoding="utf-8").splitlines(), 1)
                           if "$sessionOutput = [System.Collections.Generic.List[object]]::new()" in line)
        expected = self.emitted()
        for label, action in (("adversary-pass20-A2-truncated", "[IO.File]::WriteAllBytes($f, [byte[]]@())"),
                              ("adversary-pass20-A4-held-open", "$global:handles += [IO.File]::Open($f, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)")):
            with self.subTest(label=label):
                folder = self.tmp / f"publish-{label}"
                folder.mkdir(exist_ok=True)
                out = folder / "reference.job.ps1"
                out.write_bytes(b"previous job\n")
                command = (f"$global:handles = @(); $null = Set-PSBreakpoint -Script {_q(str(GENERATOR))} -Line {decide_line} -Action {{ "
                           f"foreach ($f in [IO.Directory]::GetFiles({_q(str(folder))})) {{ if ($f -ne {_q(str(out))}) {{ {action} }} }} }}; "
                           f"try {{ $lines = @(try {{ & {_q(str(GENERATOR))} {call}{_q(str(out))} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                           "$code = $LASTEXITCODE } finally { foreach ($h in $global:handles) { $h.Dispose() } }; Write-Output \"CODE=$code\"; $lines")
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn("CODE=0", proc.stdout, f"adversary pass-20 {label}: the run did not write its verified job: " + proc.stdout + proc.stderr)
                self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
                self.assertEqual(out.read_text(encoding="utf-8"), expected, "the job at -OutFile is not the generator's job")
                self.assertEqual(sorted(path.name for path in folder.iterdir()), [out.name], "the run left a file beside its job")

    def test_the_part_of_the_generator_that_runs_in_the_callers_session_deletes_and_renames_nothing(self) -> None:
        # adversary pass-20 A1 and A3 on cd967270: the session's staging cleanup was a pathname delete outside the owner-footage census (A1), and a refused run
        # deleted, by the public name, a concurrent run's verified job (A3: run A's rename, run B's rename and verification, then A's mismatch deleted B's job).
        # The session now writes the verified bytes and nothing else: no delete, rename, move or copy of any path, so no run can remove another run's job.
        text = GENERATOR.read_text(encoding="utf-8")
        end = text.index("# --- ISOLATION (end) ---")
        session = text[:end]
        code = "\n".join(line.split("#", 1)[0] if not line.lstrip().startswith("#") else "" for line in session.splitlines())
        found = re.findall(r"\[(?:System\.)?IO\.(?:File|Directory|FileInfo|DirectoryInfo)\]::(?:Delete|Move|Replace|Copy)\b|\.(?:Delete|MoveTo|Replace|CopyTo)\(", code)
        self.assertEqual(found, [], "the part of the generator a caller's session runs deletes or renames a path")

    def test_a_publish_the_destination_refuses_leaves_the_destination_and_no_staging_file(self) -> None:
        # adversary pass-19 A5 on 5c25bcdb (see the test above)
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        call = f"-SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} -OutFile "
        folder = self.tmp / "publish-a5-held"
        folder.mkdir(exist_ok=True)
        out = folder / "reference.job.ps1"
        out.write_bytes(b"previous job\n")
        command = (f"$held = [IO.File]::Open({_q(str(out))}, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read); "
                   f"try {{ $lines = @(try {{ & {_q(str(GENERATOR))} {call}{_q(str(out))} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                   "$code = $LASTEXITCODE } finally { $held.Dispose() }; Write-Output \"CODE=$code\"; $lines")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_JOB_PUBLISH_FAILED", proc.stdout, proc.stdout + proc.stderr)
        self.assertIn(f"CODE={REFUSED_EXIT}", proc.stdout)
        self.assertEqual(out.read_bytes(), b"previous job\n", "the held destination changed")
        self.assertEqual(self._staging_files(folder), [], "adversary pass-19 A5: a refused publish left the staging job behind")

    def test_a_direct_child_form_run_names_the_job_it_wrote(self) -> None:
        # adversary pass-19 A3 on 5c25bcdb, its own input: the exact child command line, the marker set to the sha256 of the generator's loaded text, -OutFile
        # actual.job.ps1 and MLVAPP_REFERENCE_FRAME_GENERATOR_PUBLIC_OUTFILE naming another path; the run wrote actual.job.ps1 and its RESULT line named the other.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        probe = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                      "[Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.UTF8Encoding]::new($false).GetBytes("
                      f"[System.Management.Automation.Language.Parser]::ParseFile({_q(str(GENERATOR))}, [ref]$null, [ref]$null).Extent.Text))).ToLowerInvariant()"])
        self.assertRegex(probe.stdout.strip(), r"^[0-9a-f]{64}$", probe.stdout + probe.stderr)
        # the child-form marker is '<sha256 of the loaded text>:<32 hex nonce>' (adversary pass-21 A2 on 004bde6a)
        marker = probe.stdout.strip() + ":" + "0123456789abcdef" * 2
        actual = self.tmp / "child-form-actual.job.ps1"
        other = self.tmp / "child-form-other.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(actual)],
                    env={**env, "MLVAPP_REFERENCE_FRAME_GENERATOR_CHILD": marker, "MLVAPP_REFERENCE_FRAME_GENERATOR_PUBLIC_OUTFILE": str(other)})
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        # adversary pass-21 A5 on 004bde6a, its own input (this direct child-form run): the internal record went to the public stdout, and its jobBytes carry
        # the owner parts' source paths. The record is printed only to the session that started the child (its parameters on standard input), never here.
        self.assertNotIn("REFERENCE_FRAME_CHILD_EMITTED=", proc.stdout, "adversary pass-21 A5: a direct child-form run printed the internal record")
        self.assertEqual([line for line in proc.stdout.splitlines() if line.strip()], [next(line for line in proc.stdout.splitlines() if line.startswith("RESULT="))],
                         "a direct child-form run printed more than its RESULT line")
        self.assertTrue(actual.exists())
        self.assertFalse(other.exists())
        result = next(line for line in proc.stdout.splitlines() if line.startswith("RESULT=REFERENCE_FRAME_JOB_EMITTED "))
        self.assertTrue(result.endswith(f" JOB={actual}"), "adversary pass-19 A3: the RESULT line names a path the run did not write: " + result)
        self.assertNotIn(str(other), proc.stdout)

    def test_an_output_path_the_base_accepts_is_still_written_through_the_isolation(self) -> None:
        # adversary pass-19 A4 on 5c25bcdb, its own input (a leaf of 'a' * 209 + '.job.ps1', here 230): the staging name was -OutFile's leaf plus
        # '.<guid>.staging', past the 255 characters one name may hold, so the child failed untyped where the base wrote the job.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        folder = self.tmp / "long-leaf"
        folder.mkdir(exist_ok=True)
        out = folder / ("a" * 230 + ".job.ps1")
        try:
            out.write_bytes(b"probe")
            out.unlink()
        except OSError as error:
            self.skipTest(f"this host cannot write the {len(str(out))}-character path at all (long paths off): {error}")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
        self.assertEqual(proc.returncode, 0, "adversary pass-19 A4: an output path the base writes failed through the isolation: " + proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
        self.assertTrue(out.exists())
        self.assertEqual(self._staging_files(folder), [])

    def test_each_files_row_of_the_result_object_is_an_ordered_dictionary_as_an_in_process_run_returned_it(self) -> None:
        # adversary pass-21 A4 on 004bde6a, its own input: $r = @(& $Generator @ValidArgs); $r[1].files[0].Contains('sha256'). The base returned each row as an
        # ordered dictionary; the isolated session rebuilt it as a pscustomobject, which has no Contains and is no IDictionary.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        out = self.tmp / "files-row-shape.job.ps1"
        command = (f"$r = @(& {_q(str(GENERATOR))} -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} "
                   f"-OutFile {_q(str(out))}); Write-Output \"CODE=$LASTEXITCODE\"; $row = @($r[1].files)[0]; "
                   "Write-Output (\"DICT=\" + ($row -is [System.Collections.IDictionary])); "
                   "Write-Output (\"CONTAINS=\" + $(try { $row.Contains('sha256') } catch { 'THREW' })); Write-Output (\"NAME=\" + $row['name'])")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("CODE=0", proc.stdout, proc.stdout + proc.stderr)
        self.assertIn("DICT=True", proc.stdout, "adversary pass-21 A4: a files row is not a dictionary: " + proc.stdout)
        self.assertIn("CONTAINS=True", proc.stdout)
        self.assertIn("NAME=capture-reference-frame.ps1", proc.stdout)

    def test_a_child_that_replays_an_earlier_runs_genuine_record_is_refused(self) -> None:
        # adversary pass-21 A2 on 004bde6a, its own input: the stdout of a genuine child run with -Seconds 60 is recorded; then an ordinary call with
        # -Seconds 30 has its generator file replaced, between the session's load and the child's start (the line-breakpoint hook of the changed-file test), by
        # a child that only repeats that stdout and exits 0. The record carried the right generator digest, its own bytes' digest and the null device, so the
        # session wrote the 60-second job under the 30-second request. It must be the typed REFERENCE_FRAME_GENERATOR_CHANGED, and no job is written.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        clone = self.tmp / "replayed-record-clone"
        if not clone.exists():
            _GeneratorCase.clone_fixture_repo(clone, self.head)
        generator = clone / "tools" / "profiling" / "bachelor" / "reference-frame-runner-job.ps1"
        generator.write_bytes(GENERATOR.read_bytes())
        lines = generator.read_text(encoding="utf-8").splitlines()
        read_line = next(number for number, line in enumerate(lines, 1) if line.strip() == "$childRefused = $null")
        start_line = next(number for number, line in enumerate(lines, 1) if "[System.Diagnostics.Process]::Start($childStart)" in line)
        recorded = self.tmp / "replayed-record-stdout.txt"
        first = self.tmp / "replayed-record-first.job.ps1"
        command = (f"$null = Set-PSBreakpoint -Script {_q(str(generator))} -Line {read_line} -Action {{ [IO.File]::WriteAllText({_q(str(recorded))}, $childStdout) }}; "
                   f"$lines = @(& {_q(str(generator))} -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(clone))} "
                   f"-Seconds 60 -OutFile {_q(str(first))}); Write-Output \"CODE=$LASTEXITCODE\"")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        self.assertIn("CODE=0", proc.stdout, "control: the first run did not emit, so there is no genuine record to replay: " + proc.stdout + proc.stderr)
        self.assertIn("REFERENCE_FRAME_CHILD_EMITTED=", recorded.read_text(encoding="utf-8"), "control: no genuine record was captured")
        replay = self.tmp / "replayed-record-child.ps1.bytes"
        replay.write_text(f"[Console]::Out.Write([IO.File]::ReadAllText({_q(str(recorded))}))\nexit 0\n", encoding="utf-8")
        original = generator.read_bytes()
        out = self.tmp / "replayed-record.job.ps1"
        command = (f"$global:target = {_q(str(generator))}; $global:bytes = [IO.File]::ReadAllBytes({_q(str(replay))}); $global:replaced = $false; "
                   f"$null = Set-PSBreakpoint -Script $global:target -Line {start_line} -Action {{ if (-not $global:replaced) {{ [IO.File]::WriteAllBytes($global:target, $global:bytes); $global:replaced = $true }} }}; "
                   f"$lines = @(try {{ & $global:target -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(clone))} -Seconds 30 "
                   f"-OutFile {_q(str(out))} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                   "Write-Output \"CODE=$LASTEXITCODE\"; Write-Output \"REPLACED=$global:replaced\"; $lines")
        try:
            proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        finally:
            generator.write_bytes(original)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("REPLACED=True", proc.stdout, "control: the generator was not replaced before its child started: " + proc.stdout + proc.stderr)
        self.assertNotIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, "adversary pass-21 A2: the session accepted a replayed record of another run")
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHANGED", proc.stdout, proc.stdout + proc.stderr)
        self.assertFalse(out.exists(), "a replayed record's job was written")

    def test_a_record_whose_result_object_has_another_shape_is_refused(self) -> None:
        # adversary pass-22 A3 on 76f90f51, its shape variant: a replaced child that copies the current marker (generator digest and nonce) from its own
        # environment and prints a record whose object.files is the JSON string 'wrong-shape'. The session returned a scalar files field and exit 0. A record
        # whose result object is not the generator's own shape (exactly its fields, files an array of { name, sha256 } rows) is the typed refusal.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        clone = self.tmp / "forged-shape-clone"
        if not clone.exists():
            _GeneratorCase.clone_fixture_repo(clone, self.head)
        generator = clone / "tools" / "profiling" / "bachelor" / "reference-frame-runner-job.ps1"
        generator.write_bytes(GENERATOR.read_bytes())
        lines = generator.read_text(encoding="utf-8").splitlines()
        start_line = next(number for number, line in enumerate(lines, 1) if "[System.Diagnostics.Process]::Start($childStart)" in line)
        forged = self.tmp / "forged-shape-child.ps1.bytes"
        forged.write_text(
            "$m = [Environment]::GetEnvironmentVariable('MLVAPP_REFERENCE_FRAME_GENERATOR_CHILD').Split(':')\n"
            "$job = [Text.UTF8Encoding]::new($false).GetBytes(\"forged job`n\")\n"
            "$sha = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($job)).ToLowerInvariant()\n"
            "$null = [Console]::In.ReadLine()\n"
            "$object = [ordered]@{ jobFile = '\\\\.\\NUL'; jobId = 'x'; jobIdentitySha256 = 'x'; sourceCommit = 'x'; toolsCommit = 'x'; clipId = 'x'; venue = 'x'; "
            "gateProfile = 'x'; startFrame = 0; gpuPlaybackRecon = 'off'; bundleDigest = 'x'; files = 'wrong-shape'; agentRoot = 'x' }\n"
            "$record = [ordered]@{ generator = $m[0]; nonce = $m[1]; jobSha256 = $sha; jobBytes = [Convert]::ToBase64String($job); "
            "line = 'RESULT=REFERENCE_FRAME_JOB_EMITTED SOURCE=x JOB=\\\\.\\NUL'; object = $object }\n"
            "'REFERENCE_FRAME_CHILD_EMITTED=' + [Convert]::ToBase64String([Text.UTF8Encoding]::new($false).GetBytes((ConvertTo-Json -InputObject $record -Compress -Depth 5)))\n"
            "exit 0\n", encoding="utf-8")
        original = generator.read_bytes()
        out = self.tmp / "forged-shape.job.ps1"
        command = (f"$global:target = {_q(str(generator))}; $global:bytes = [IO.File]::ReadAllBytes({_q(str(forged))}); $global:replaced = $false; "
                   f"$null = Set-PSBreakpoint -Script $global:target -Line {start_line} -Action {{ if (-not $global:replaced) {{ [IO.File]::WriteAllBytes($global:target, $global:bytes); $global:replaced = $true }} }}; "
                   f"$r = @(try {{ & $global:target -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(clone))} "
                   f"-OutFile {_q(str(out))} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                   "Write-Output \"CODE=$LASTEXITCODE\"; Write-Output \"REPLACED=$global:replaced\"; $r | ForEach-Object { if ($_ -is [string]) { $_ } else { 'FILES=' + $_.files.GetType().Name } }")
        try:
            proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        finally:
            generator.write_bytes(original)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("REPLACED=True", proc.stdout, "control: the generator was not replaced before its child started: " + proc.stdout + proc.stderr)
        self.assertNotIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, "adversary pass-22 A3: a record of another shape was accepted: " + proc.stdout)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHANGED", proc.stdout, proc.stdout + proc.stderr)
        self.assertFalse(out.exists(), "a record of another shape had its job written")

    def test_a_genuine_record_of_another_request_given_this_runs_nonce_is_refused(self) -> None:
        # adversary pass-22 A3 on 76f90f51, its own input: a replaced child prints the genuine record of an earlier same-head run with -Seconds 60, changing
        # ONLY its nonce to the current marker's, and exits 0. The digest and the nonce matched, so a -Seconds 30 request published the 60-second job. The
        # record must be the record of THIS request: each request value it states (here -Seconds, -PresentedFrames and -BuildManifestSha256, one at a time)
        # differing is the typed REFERENCE_FRAME_GENERATOR_CHANGED, and nothing is written. Control: the same record replayed under the very request that
        # made it is accepted, so the refusals come from the request binding and not from the replay itself.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        clone = self.tmp / "renonced-record-clone"
        if not clone.exists():
            _GeneratorCase.clone_fixture_repo(clone, self.head)
        generator = clone / "tools" / "profiling" / "bachelor" / "reference-frame-runner-job.ps1"
        generator.write_bytes(GENERATOR.read_bytes())
        lines = generator.read_text(encoding="utf-8").splitlines()
        read_line = next(number for number, line in enumerate(lines, 1) if line.strip() == "$childRefused = $null")
        start_line = next(number for number, line in enumerate(lines, 1) if "[System.Diagnostics.Process]::Start($childStart)" in line)
        other_manifest = "cd" * 32
        recorded = self.tmp / "renonced-record-stdout.txt"
        first = self.tmp / "renonced-record-first.job.ps1"
        command = (f"$null = Set-PSBreakpoint -Script {_q(str(generator))} -Line {read_line} -Action {{ [IO.File]::WriteAllText({_q(str(recorded))}, $childStdout) }}; "
                   f"$lines = @(& {_q(str(generator))} -SourceCommit {self.head} -BuildManifestSha256 {other_manifest} -ClipId {CLIP_ID} -RepoRoot {_q(str(clone))} "
                   f"-Seconds 60 -PresentedFrames 5 -OutFile {_q(str(first))}); Write-Output \"CODE=$LASTEXITCODE\"")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        self.assertIn("CODE=0", proc.stdout, "control: the first run did not emit, so there is no genuine record to replay: " + proc.stdout + proc.stderr)
        self.assertIn("REFERENCE_FRAME_CHILD_EMITTED=", recorded.read_text(encoding="utf-8"), "control: no genuine record was captured")
        # the replaced child: the recorded record, its nonce set to the one in this run's marker, everything else as the genuine run printed it
        renonce = self.tmp / "renonced-record-child.ps1.bytes"
        renonce.write_text(
            "$m = [Environment]::GetEnvironmentVariable('MLVAPP_REFERENCE_FRAME_GENERATOR_CHILD').Split(':')\n"
            "$null = [Console]::In.ReadLine()\n"
            f"foreach ($line in [IO.File]::ReadAllLines({_q(str(recorded))})) {{\n"
            "  if ($line.StartsWith('REFERENCE_FRAME_CHILD_EMITTED=')) {\n"
            "    $json = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($line.Substring(30)))\n"
            "    $json = [regex]::Replace($json, '\"nonce\":\"[0-9a-f]{32}\"', '\"nonce\":\"' + $m[1] + '\"')\n"
            "    'REFERENCE_FRAME_CHILD_EMITTED=' + [Convert]::ToBase64String([Text.UTF8Encoding]::new($false).GetBytes($json))\n"
            "  } else { $line }\n"
            "}\n"
            "exit 0\n", encoding="utf-8")
        for label, request, accepted in (("adversary-pass22-A3-seconds", f"-BuildManifestSha256 {other_manifest} -Seconds 30 -PresentedFrames 5", False),
                                         ("presented-frames", f"-BuildManifestSha256 {other_manifest} -Seconds 60", False),
                                         ("build-manifest", f"-BuildManifestSha256 {MANIFEST_SHA} -Seconds 60 -PresentedFrames 5", False),
                                         ("control-the-same-request", f"-BuildManifestSha256 {other_manifest} -Seconds 60 -PresentedFrames 5", True)):
            with self.subTest(label=label):
                original = generator.read_bytes()
                out = self.tmp / f"renonced-record-{label}.job.ps1"
                command = (f"$global:target = {_q(str(generator))}; $global:bytes = [IO.File]::ReadAllBytes({_q(str(renonce))}); $global:replaced = $false; "
                           f"$null = Set-PSBreakpoint -Script $global:target -Line {start_line} -Action {{ if (-not $global:replaced) {{ [IO.File]::WriteAllBytes($global:target, $global:bytes); $global:replaced = $true }} }}; "
                           f"$lines = @(try {{ & $global:target -SourceCommit {self.head} -ClipId {CLIP_ID} -RepoRoot {_q(str(clone))} {request} "
                           f"-OutFile {_q(str(out))} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                           "Write-Output \"CODE=$LASTEXITCODE\"; Write-Output \"REPLACED=$global:replaced\"; $lines")
                try:
                    proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                finally:
                    generator.write_bytes(original)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn("REPLACED=True", proc.stdout, "control: the generator was not replaced before its child started: " + proc.stdout + proc.stderr)
                if accepted:
                    self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, "control: the record of this very request was not accepted: " + proc.stdout + proc.stderr)
                    self.assertEqual(out.read_bytes(), first.read_bytes())
                else:
                    self.assertNotIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, "adversary pass-22 A3: the record of another request was accepted: " + proc.stdout)
                    self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHANGED", proc.stdout, proc.stdout + proc.stderr)
                    self.assertFalse(out.exists(), "the record of another request had its job written")
        # adversary r10 pass A3 on d3253915, its own inputs: the genuine record of THIS request (the control above) with only its object changed: files
        # [] (an empty bundle the job contradicts), startFrame the string "120", a files row repeated, a row's sha256 another string. Each is not the
        # generator's own object and is refused; nothing is written.
        mutated = self.tmp / "mutated-record-child.ps1.bytes"
        mutated.write_text(
            "$m = [Environment]::GetEnvironmentVariable('MLVAPP_REFERENCE_FRAME_GENERATOR_CHILD').Split(':')\n"
            "$mutation = [Environment]::GetEnvironmentVariable('REFFRAME_TEST_RECORD_MUTATION')\n"
            "$null = [Console]::In.ReadLine()\n"
            f"foreach ($line in [IO.File]::ReadAllLines({_q(str(recorded))})) {{\n"
            "  if ($line.StartsWith('REFERENCE_FRAME_CHILD_EMITTED=')) {\n"
            "    $r = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($line.Substring(30))) | ConvertFrom-Json -AsHashtable\n"
            "    $r['nonce'] = $m[1]\n"
            "    switch ($mutation) {\n"
            "      'files-empty' { $r['object']['files'] = @() }\n"
            "      'start-frame-string' { $r['object']['startFrame'] = [string]$r['object']['startFrame'] }\n"
            "      'files-row-repeated' { $r['object']['files'] = @($r['object']['files'][0], $r['object']['files'][0]) + @($r['object']['files'] | Select-Object -Skip 1) }\n"
            "      'files-sha-other' { $r['object']['files'][0]['sha256'] = 'not-a-digest' }\n"
            # adversary r10 pass-2 A2 on d5df4dd2, its metadata-only siblings: the object's start frame or bundle digest changed and the RESULT line
            # rewritten to match, the job bytes left genuine. A start frame below 0 is one no gate spec admits; the bundle digest is a function of the
            # files rows (sha256 of their sorted '<sha256>  <name>' lines), so any other value, hex or not, contradicts the job's own bundle.
            "      'start-frame-negative' { $old = [string]$r['object']['startFrame']; $r['object']['startFrame'] = -1; $r['line'] = $r['line'].Replace(' START_FRAME=' + $old + ' ', ' START_FRAME=-1 ') }\n"
            "      'bundle-digest-text' { $old = [string]$r['object']['bundleDigest']; $r['object']['bundleDigest'] = 'not-a-digest'; $r['line'] = $r['line'].Replace(' BUNDLE_DIGEST=' + $old, ' BUNDLE_DIGEST=not-a-digest') }\n"
            "      'bundle-digest-hex' { $old = [string]$r['object']['bundleDigest']; $new = ('a' * 64); $r['object']['bundleDigest'] = $new; $r['line'] = $r['line'].Replace(' BUNDLE_DIGEST=' + $old, ' BUNDLE_DIGEST=' + $new) }\n"
            # adversary r11 pass-2 A5 on 15fb5be1, its own input: the genuine 'off' record given to an 'on' request, object.gpuPlaybackRecon set to on
            # and GPU_PLAYBACK_RECON=on inserted before JOB= in the RESULT line; the job bytes (which assign the recon 'off') left genuine
            "      'recon-on-object-and-line' { $r['object']['gpuPlaybackRecon'] = 'on'; $r['line'] = $r['line'].Replace(' JOB=', ' GPU_PLAYBACK_RECON=on JOB=') }\n"
            # r16, adversary r16 pass A2 on 49b39df0, its own input and its class: a second write of a bound name inserted after the job's column-0
            # '$Seconds = 60' line, the job bytes and jobSha256 updated to match, everything else genuine. A leading space, another letter case, a scope
            # prefix, a type constraint, a compound operator or ++ each escaped a prefix match, and the job then passed 30 under the 60-second identity.
            "      { $_ -like 'job-second-write-*' -or $_ -like 'job-local-*' } {\n"
            "        $insert = @{ 'job-second-write-leading-space' = ' $Seconds = 30'; 'job-second-write-lower-case' = '$seconds = 30'; 'job-second-write-script-scope' = '$script:Seconds = 30';\n"
            "                     'job-second-write-typed' = '[int]$Seconds = 30'; 'job-second-write-compound' = '$Seconds -= 30'; 'job-second-write-increment' = '$Seconds++';\n"
            "                     'job-second-write-multiple' = '$unused, $Seconds = 1, 30'; 'job-second-write-foreach' = 'foreach ($Seconds in @(30)) { }';\n"
            # r16, adversary r16 pass A2 on 6d097faf, its own input: a helper's own local, assigned inside a `& { }` block, is not the job's $Seconds (the
            # genuine tooling variant was refused); a block that runs in the caller's scope (dot-sourced, ForEach-Object) still writes it
            "                     'job-local-write-in-an-ampersand-block' = 'function Test-ReferenceFrameUnusedHelper { $seconds = & { $seconds = [math]::Max(0.001, 1.0); $seconds }; $seconds }';\n"
            "                     'job-second-write-dot-sourced-block' = '. { $Seconds = 30 }'; 'job-second-write-foreach-object' = '@(1) | ForEach-Object { $Seconds = 30 }' }[$mutation]\n"
            "        $text = [Text.UTF8Encoding]::new($false).GetString([Convert]::FromBase64String([string]$r['jobBytes']))\n"
            "        $anchor = [regex]::Match($text, '(?m)^\\$Seconds = 60\\r?\\n')\n"
            "        if (-not $anchor.Success) { throw 'mutation anchor vanished' }\n"
            "        $text = $text.Insert($anchor.Index + $anchor.Length, $insert + \"`r`n\")\n"
            "        $bytes = [Text.UTF8Encoding]::new($false).GetBytes($text)\n"
            "        $r['jobBytes'] = [Convert]::ToBase64String($bytes); $r['jobSha256'] = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)).ToLowerInvariant()\n"
            "      }\n"
            "    }\n"
            "    'REFERENCE_FRAME_CHILD_EMITTED=' + [Convert]::ToBase64String([Text.UTF8Encoding]::new($false).GetBytes((ConvertTo-Json -InputObject $r -Compress -Depth 6)))\n"
            "  } else { $line }\n"
            "}\n"
            "exit 0\n", encoding="utf-8")
        for mutation in ("none", "files-empty", "start-frame-string", "files-row-repeated", "files-sha-other", "start-frame-negative", "bundle-digest-text", "bundle-digest-hex",
                         "recon-on-object-and-line", "job-second-write-leading-space", "job-second-write-lower-case", "job-second-write-script-scope",
                         "job-second-write-typed", "job-second-write-compound", "job-second-write-increment", "job-second-write-multiple", "job-second-write-foreach",
                         "job-local-write-in-an-ampersand-block", "job-second-write-dot-sourced-block", "job-second-write-foreach-object"):
            with self.subTest(label=f"adversary-r10-A3-{mutation}"):
                original = generator.read_bytes()
                out = self.tmp / f"mutated-record-{mutation}.job.ps1"
                recon = "-GpuPlaybackRecon on " if mutation.startswith("recon-on") else ""
                command = (f"$global:target = {_q(str(generator))}; $global:bytes = [IO.File]::ReadAllBytes({_q(str(mutated))}); $global:replaced = $false; "
                           f"$null = Set-PSBreakpoint -Script $global:target -Line {start_line} -Action {{ if (-not $global:replaced) {{ [IO.File]::WriteAllBytes($global:target, $global:bytes); $global:replaced = $true }} }}; "
                           f"$lines = @(try {{ & $global:target -SourceCommit {self.head} -ClipId {CLIP_ID} -RepoRoot {_q(str(clone))} -BuildManifestSha256 {other_manifest} {recon}"
                           f"-Seconds 60 -PresentedFrames 5 -OutFile {_q(str(out))} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                           "Write-Output \"CODE=$LASTEXITCODE\"; Write-Output \"REPLACED=$global:replaced\"; $lines")
                try:
                    proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command],
                                env={**env, "REFFRAME_TEST_RECORD_MUTATION": mutation})
                finally:
                    generator.write_bytes(original)
                self.assertIn("REPLACED=True", proc.stdout, "control: the generator was not replaced before its child started: " + proc.stdout + proc.stderr)
                if mutation == "none" or mutation.startswith("job-local-"):
                    self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, f"control ({mutation}): a record whose job writes no bound name of the job's scope was not accepted: " + proc.stdout + proc.stderr)
                else:
                    self.assertNotIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, f"adversary r10 A3: a record with {mutation} was accepted: " + proc.stdout)
                    self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHANGED", proc.stdout, proc.stdout + proc.stderr)
                    self.assertFalse(out.exists())

    def test_a_replaced_child_that_writes_much_before_it_reads_its_input_never_deadlocks_the_session(self) -> None:
        # adversary r10 pass A5 on d3253915, its own input: -AgentRoot (' ' * 32760) makes the session's one stdin line about 43 KiB, more than a pipe holds,
        # and a replaced child writes 1 MiB to stderr (then, in the second case, stdout) before it reads that line, then exits 0 with no record. The session
        # started draining the child's output only after its stdin write returned, so both sides blocked. It must end in the typed changed-generator refusal.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        clone = self.tmp / "chatty-child-clone"
        if not clone.exists():
            _GeneratorCase.clone_fixture_repo(clone, self.head)
        generator = clone / "tools" / "profiling" / "bachelor" / "reference-frame-runner-job.ps1"
        generator.write_bytes(GENERATOR.read_bytes())
        lines = generator.read_text(encoding="utf-8").splitlines()
        start_line = next(number for number, line in enumerate(lines, 1) if "[System.Diagnostics.Process]::Start($childStart)" in line)
        for stream in ("Error", "Out"):
            with self.subTest(label=f"adversary-r10-A5-std{stream.lower()}"):
                chatty = self.tmp / f"chatty-child-{stream}.ps1.bytes"
                chatty.write_text(f"[Console]::{stream}.Write('x' * 1048576)\n[Console]::{stream}.Flush()\n$null = [Console]::In.ReadLine()\nexit 0\n", encoding="utf-8")
                original = generator.read_bytes()
                out = self.tmp / f"chatty-child-{stream}.job.ps1"
                command = (f"$global:target = {_q(str(generator))}; $global:bytes = [IO.File]::ReadAllBytes({_q(str(chatty))}); $global:replaced = $false; "
                           f"$null = Set-PSBreakpoint -Script $global:target -Line {start_line} -Action {{ if (-not $global:replaced) {{ [IO.File]::WriteAllBytes($global:target, $global:bytes); $global:replaced = $true }} }}; "
                           f"$lines = @(try {{ & $global:target -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(clone))} "
                           f"-AgentRoot (' ' * 32760) -OutFile {_q(str(out))} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                           "Write-Output \"CODE=$LASTEXITCODE\"; Write-Output \"REPLACED=$global:replaced\"; $lines")
                try:
                    proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], timeout=120, env=env)
                except subprocess.TimeoutExpired:
                    self.fail(f"adversary r10 A5: the session and a child writing 1 MiB to std{stream.lower()} before reading its input deadlocked")
                finally:
                    generator.write_bytes(original)
                self.assertIn("REPLACED=True", proc.stdout, "control: the generator was not replaced before its child started: " + proc.stdout[:2000] + proc.stderr[:2000])
                self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_GENERATOR_CHANGED", proc.stdout, proc.stdout[:2000] + proc.stderr[:2000])
                self.assertFalse(out.exists())

    def test_a_write_that_fails_after_the_destination_was_opened_or_a_folder_created_is_never_a_typed_refusal(self) -> None:
        # adversary pass-21 A1 on 004bde6a and pass-22 A2 on 76f90f51, their own inputs: an existing job 'previous job\n' whose volume lets the session open
        # (and so truncate) it and then fails the write (here a byte-range lock another handle holds, which Windows reports at the write, after the open
        # truncated the file), and an -OutFile that names a folder that does not exist yet ('<folder>\new\'). Both were reported as the typed exit-21
        # REFERENCE_FRAME_JOB_PUBLISH_FAILED, whose contract is "nothing written", after the previous job was lost or the folder was created. A typed refusal
        # is now only an open that failed before anything was created; a failure after the open or after a folder was created throws untyped, as the base did.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        call = f"-SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} -OutFile "
        folder = self.tmp / "publish-after-open"
        folder.mkdir(exist_ok=True)
        locked = folder / "reference.job.ps1"
        locked.write_bytes(b"previous job\n")
        missing = folder / "new"
        for label, target, pre, post in (
                ("adversary-pass21-A1-write-fails-after-the-open", str(locked),
                 f"$held = [IO.FileStream]::new({_q(str(locked))}, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete); $held.Lock(0, 100000000); ",
                 "$held.Unlock(0, 100000000); $held.Dispose()"),
                ("adversary-pass22-A2-folder-created", str(missing) + "\\", "", "")):
            with self.subTest(label=label):
                command = (f"{pre}try {{ $lines = @(try {{ & {_q(str(GENERATOR))} {call}{_q(target)} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                           f"$code = $LASTEXITCODE }} finally {{ {post} }}; Write-Output \"CODE=$code\"; $lines")
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertNotIn("RESULT=REFERENCE_FRAME_JOB_REFUSED", proc.stdout, f"{label}: a typed 'nothing written' refusal after something was written: " + proc.stdout)
                self.assertIn("THREW REFERENCE_FRAME_JOB_WRITE_FAILED", proc.stdout, proc.stdout + proc.stderr)

    def test_a_folder_another_run_created_first_is_never_counted_as_this_runs(self) -> None:
        # r17, adversary r16 pass A3 on cf62b0fa, its own input: two runs share a missing output folder. Run B creates it after run A has seen it missing and
        # before A's own create, and holds A's destination open (FileShare.Read). A's CreateDirectory returned B's folder, A counted it as its own ("exists
        # afterwards"), and the failed open threw the untyped REFERENCE_FRAME_JOB_WRITE_FAILED although A created nothing and wrote nothing: the typed refusal
        # REFERENCE_FRAME_JOB_PUBLISH_FAILED (exit 21) was owed. The interleaving is exact, not timed: a line breakpoint on the session's folder-create call
        # (every code line of the session part that calls CreateDirectory: `::CreateDirectory(`, or the exclusive create's `.Invoke(`) runs B's step just
        # before A's k-th create attempt. Swept over the missing depth (1 and 2 levels) and k: B first (A created nothing: typed), B after A made the outer
        # level (A created a folder: untyped, as the base), and never (control: the job is written).
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        call = f"-SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} -OutFile "
        text = GENERATOR.read_text(encoding="utf-8")
        session_end = text[:text.index("# --- ISOLATION (end) ---")].count("\n") + 1
        # (compared ignoring case, as PowerShell names are: $createDirectoryExclusive.Invoke( is such a call)
        create_lines = [number for number, line in enumerate(text.splitlines(), 1)
                        if number < session_end and not line.lstrip().startswith("#") and "createdirectory" in line.split("#", 1)[0].lower()
                        and ("::createdirectory(" in line.lower() or ".invoke(" in line.lower())]
        self.assertNotEqual(create_lines, [], "the session part has no folder-create call")
        for depth in (1, 2):
            for steal_at in (1, 2, 0):
                if steal_at > depth:
                    continue
                label = f"depth-{depth}-steal-{steal_at or 'never'}"
                with self.subTest(label=label):
                    root = self.tmp / f"race-r17-{label}"
                    root.mkdir(exist_ok=True)
                    final_dir = root.joinpath(*[f"level{index}" for index in range(1, depth + 1)])
                    out = final_dir / "reference.job.ps1"
                    action = (f"$global:rfHits++; if ($global:rfHits -eq {steal_at}) {{ [void][IO.Directory]::CreateDirectory({_q(str(final_dir))}); "
                              f"$global:rfHeld = [IO.FileStream]::new({_q(str(out))}, [IO.FileMode]::Create, [IO.FileAccess]::Write, [IO.FileShare]::Read); $global:rfStole = $true }}")
                    command = (f"$global:rfHits = 0; $global:rfStole = $false; $global:rfHeld = $null; "
                               f"$null = Set-PSBreakpoint -Script {_q(str(GENERATOR))} -Line {','.join(str(line) for line in create_lines)} -Action {{ {action} }}; "
                               f"try {{ $lines = @(try {{ & {_q(str(GENERATOR))} {call}{_q(str(out))} | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                               "$code = $LASTEXITCODE } finally { if ($null -ne $global:rfHeld) { $global:rfHeld.Dispose() } }; "
                               "Write-Output \"STOLE=$($global:rfStole) HITS=$($global:rfHits) CODE=$code\"; $lines")
                    proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
                    self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                    if steal_at == 0:
                        self.assertIn("STOLE=False", proc.stdout, proc.stdout)
                        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout, f"{label}: control: the job was not written: " + proc.stdout + proc.stderr)
                        self.assertEqual(out.read_text(encoding="utf-8"), self.emitted())
                        continue
                    self.assertIn("STOLE=True", proc.stdout, f"{label}: control: the other run's step never ran before this run's create attempt {steal_at}: " + proc.stdout)
                    self.assertEqual(out.read_bytes(), b"", f"{label}: this run wrote into the other run's held destination")
                    if steal_at == 1:
                        self.assertNotIn("THREW", proc.stdout, f"adversary r16 A3 on cf62b0fa ({label}): a run that created no folder and wrote nothing threw untyped: " + proc.stdout)
                        self.assertIn("RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=REFERENCE_FRAME_JOB_PUBLISH_FAILED", proc.stdout, proc.stdout + proc.stderr)
                        self.assertIn(f"CODE={REFUSED_EXIT}", proc.stdout)
                    else:
                        self.assertNotIn("RESULT=REFERENCE_FRAME_JOB_REFUSED", proc.stdout, f"{label}: a typed 'nothing written' refusal after this run created a folder: " + proc.stdout)
                        self.assertIn("THREW REFERENCE_FRAME_JOB_WRITE_FAILED", proc.stdout, proc.stdout + proc.stderr)

    def test_a_bound_value_reaches_the_child_exactly_whatever_its_length_or_text(self) -> None:
        # adversary pass-21 A3 on 004bde6a and pass-22 A1 on 76f90f51, their own inputs: every bound parameter went to the child on its command line as
        # `-Name:value`, so -AgentRoot (' ' * 32760), which the base read as blank and replaced by the venue root, made the command line too long for Windows
        # (CHILD_UNSTARTABLE), and -ConsentPath '$false' (here a consent file literally named $false in the caller's location) reached the child's pwsh -File
        # binder as the boolean, i.e. 'False'. The free-text parameters now reach the child on its standard input, exactly.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        call = f"-SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} -OutFile "
        out = self.tmp / "argv-long-agent-root.job.ps1"
        command = (f"$lines = @(try {{ & {_q(str(GENERATOR))} {call}{_q(str(out))} -AgentRoot (' ' * 32760) | ForEach-Object {{ [string]$_ }} }} catch {{ 'THREW ' + $_.Exception.Message }}); "
                   "Write-Output \"CODE=$LASTEXITCODE\"; $lines")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("CODE=0", proc.stdout, "adversary pass-21 A3: a 32760-character -AgentRoot the base read as blank was refused: " + proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
        folder = self.tmp / "argv-dollar-false"
        folder.mkdir(exist_ok=True)
        (folder / "$false").write_bytes((self.repo / "tools" / "profiling" / "dual-venue" / "venue-clip-consent.json").read_bytes())
        out = self.tmp / "argv-dollar-false.job.ps1"
        command = (f"Set-Location -LiteralPath {_q(str(folder))}; $lines = @(try {{ & {_q(str(GENERATOR))} {call}{_q(str(out))} -OfflineTestMode -ConsentPath '$false' "
                   "| ForEach-Object { [string]$_ } } catch { 'THREW ' + $_.Exception.Message }); Write-Output \"CODE=$LASTEXITCODE\"; $lines")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("CODE=0", proc.stdout, "adversary pass-22 A1: -ConsentPath '$false' did not reach the child as the path $false: " + proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)

    def test_a_job_the_folder_lets_the_caller_overwrite_but_not_add_is_still_written(self) -> None:
        # adversary pass-20 A6 on cd967270, its own input: the job already exists and the caller may write it, but the folder denies adding a file
        # (FILE_ADD_FILE). The base overwrote the job in place; the isolation's new staging leaf could not be created, so the child failed untyped.
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        folder = self.tmp / "managed-no-add-file"
        folder.mkdir(exist_ok=True)
        out = folder / "reference.job.ps1"
        out.write_bytes(b"previous job\n")
        user = subprocess.run(["whoami"], capture_output=True, text=True, check=True).stdout.strip()
        subprocess.run(["icacls", str(folder), "/deny", f"{user}:(WD)"], capture_output=True, text=True, check=True)
        try:
            with self.assertRaises(OSError, msg="control: the folder still lets the caller add a file, so this case proves nothing"):
                (folder / "probe-add.txt").write_bytes(b"x")
            proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                         "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
        finally:
            subprocess.run(["icacls", str(folder), "/remove:d", user], capture_output=True, text=True, check=True)
        self.assertEqual(proc.returncode, 0, "adversary pass-20 A6: a job the base overwrote in place failed through the isolation: " + proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
        self.assertEqual(out.read_text(encoding="utf-8"), self.emitted())
        self.assertEqual(sorted(path.name for path in folder.iterdir()), [out.name])

    def test_an_admission_refusal_reaches_the_caller_exactly_as_it_was_printed(self) -> None:
        # adversary pass-19 A6 on 5c25bcdb, its own input: ownerFootage.refusal with a leading space. The child printed its refusal and exited 21, and the session's
        # `CODE=\S` pattern dropped the line and threw untyped. The class: a refusal reason holding a line break reached the caller cut at the break.
        owner = {"venue": "bachelor", "clipId": CLIP_ID, "ownerLine": f"CLIP bachelor: {CLIP_ID}",
                 "ownerLineSha256": hashlib.sha256(f"CLIP bachelor: {CLIP_ID}".encode()).hexdigest(),
                 "recordedUtc": "2026-10-01T22:20:00Z", "recordedBy": "owner"}
        consent = self.tmp / "refusal-text-consent.json"
        consent.write_text(json.dumps({"schema": CONSENT_SCHEMA, "records": [owner]}), encoding="utf-8")
        for label, refusal in (("adversary-pass19-A6-leading-space", " OWNER_CLIP_REFUSED_PENDING_CROSS_VOLUME_2"),
                               ("line-break", "OWNER_CLIP_REFUSED_FIRST\nSECOND_LINE"),
                               # adversary pass-20 A5 on cd967270, its own input: the reason also holds an empty record-looking line BEFORE the real record
                               ("adversary-pass20-A5-record-prefix", "OWNER_FIRST\nREFERENCE_FRAME_CHILD_REFUSED=\nSECOND_LINE")):
            with self.subTest(label=label):
                table_doc = json.loads((self.repo / "tools" / "profiling" / "dual-venue" / "venues.json").read_text(encoding="utf-8"))
                table_doc["ownerFootage"] = {"cleanupClassGone": False, "refusal": refusal}
                table = self.tmp / f"refusal-text-{label}-venues.json"
                table.write_text(json.dumps(table_doc), encoding="utf-8")
                proc, out = self.generate(f"refusal-text-{label}", "-OfflineTestMode", "-ConsentPath", str(consent), "-VenueTablePath", str(table))
                self.assertNotIn("GENERATOR_FAILED", proc.stdout + proc.stderr, "adversary pass-19 A6: an admission refusal was rethrown untyped")
                self.refused(proc, refusal)
                self.assertFalse(out.exists())

    def test_the_part_of_the_generator_that_runs_in_the_callers_session_runs_no_command(self) -> None:
        # r7, the class of adversary pass-15 A1 and pass-16 A1/A2: any command the generator looks up in the caller's session can be the caller's function, alias
        # or default. Everything before the ISOLATION (end) marker (the part a caller's session runs) is language and .NET calls only: no CommandAst at all.
        command = ("$ast = [System.Management.Automation.Language.Parser]::ParseFile(" + _q(str(GENERATOR)) + ", [ref]$null, [ref]$null); "
                   "$end = @($ast.Extent.Text -split \"`n\" | Select-String -SimpleMatch '# --- ISOLATION (end) ---' | ForEach-Object { $_.LineNumber }); "
                   "Write-Output ('END=' + ($end -join ',')); "
                   "if ($end.Count -eq 1) { foreach ($c in @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true))) { "
                   "if ($c.Extent.StartLineNumber -lt $end[0]) { Write-Output ('COMMAND ' + $c.Extent.StartLineNumber + ' ' + $c.Extent.Text) } } }")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        ends = [line.split("=", 1)[1] for line in proc.stdout.splitlines() if line.startswith("END=")]
        self.assertEqual(len(ends), 1, proc.stdout)
        self.assertRegex(ends[0], r"^[0-9]+$", "the generator has no single ISOLATION (end) marker")
        self.assertGreater(int(ends[0]), 150, "the ISOLATION (end) marker sits before the parameter block's end")
        self.assertEqual([line for line in proc.stdout.splitlines() if line.startswith("COMMAND ")], [], "a command runs in the caller's session")

    def test_the_py_launcher_is_resolved_once_to_the_interpreter_it_selects(self) -> None:
        # adversary pass-16 A5 on e538cbe1, its class: with no python.exe on PATH, Python was `py.exe -3`, and each of the probe, the validator and the resolver
        # started the LAUNCHER again, which re-reads its selection (PY_PYTHON3, the registry) every time, so the three could run three interpreters. The launcher is
        # now asked once for the interpreter it selects (sys.executable), and every Python step runs that file. Resolve-ReferenceFramePython is run from the
        # generator's own AST in a test session whose application lookup finds py.exe and no python.exe (the session's Get-Command is the test's seam: the
        # generator's child runs it with no caller functions, so this case drives only the function's launcher branch).
        launcher = shutil.which("py.exe")
        if launcher is None:
            self.skipTest("no py launcher on this host")
        command = ("$ast = [System.Management.Automation.Language.Parser]::ParseFile(" + _q(str(GENERATOR)) + ", [ref]$null, [ref]$null); "
                   "$f = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Resolve-ReferenceFramePython' }, $true); "
                   "function Stop-Refused([string]$Code) { Write-Output \"REFUSED=$Code\"; exit 21 }; "
                   "function Get-Command { param([string]$Name, $CommandType, $ErrorAction) if ($Name -ceq 'python.exe') { return $null }; "
                   "Microsoft.PowerShell.Core\\Get-Command -Name $Name -CommandType Application -ErrorAction SilentlyContinue }; "
                   "Invoke-Expression $f.Extent.Text; $r = @(Resolve-ReferenceFramePython); "
                   "Write-Output ('COUNT=' + $r.Count); for ($i = 0; $i -lt $r.Count; $i++) { Write-Output ('ITEM' + $i + '=' + $r[$i]) }")
        env = dict(os.environ)
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        lines = {line.split("=", 1)[0]: line.split("=", 1)[1] for line in proc.stdout.splitlines() if "=" in line}
        self.assertEqual(lines.get("COUNT"), "1", "Python is still the launcher plus its selector, re-resolved at every step: " + proc.stdout)
        selected = lines.get("ITEM0", "")
        self.assertTrue(os.path.isabs(selected) and os.path.isfile(selected), proc.stdout)
        self.assertNotEqual(os.path.normcase(os.path.basename(selected)), "py.exe", proc.stdout)
        expected = subprocess.run([launcher, "-3", "-I", "-S", "-c", "import sys; print(sys.executable)"], capture_output=True, text=True, env=env).stdout.strip()
        self.assertEqual(os.path.normcase(selected), os.path.normcase(expected))

    def test_the_interpreter_the_launcher_selects_is_read_exactly_whatever_its_path_holds(self) -> None:
        # adversary pass-17 A4 on 5cdbc92f, its own input: the launcher's answer was read as native text, which PowerShell decodes with the console's code page,
        # so an interpreter under C:\Users\José\... came back as another path and a working Python was refused (REFERENCE_FRAME_NO_PYTHON). The interpreter now
        # prints its path as the hex of its UTF-8 bytes (ASCII), decoded exactly. Driven with a venv under a directory named with an e-acute, whose own
        # launcher stand-in (a py.cmd beside its python.exe, ASCII text only: it drops the -3 and runs %~dp0python.exe) the function's application lookup finds.
        venv = self.tmp / "venv-Jos\u00e9"
        if not (venv / "Scripts" / "python.exe").exists():
            subprocess.run([*_generator_python(), "-m", "venv", "--without-pip", str(venv)], check=True, capture_output=True)
        stand_in = venv / "Scripts" / "py.cmd"
        stand_in.write_text('@"%~dp0python.exe" %2 %3 %4 %5 %6 %7 %8 %9\r\n', encoding="ascii")
        command = ("$ast = [System.Management.Automation.Language.Parser]::ParseFile(" + _q(str(GENERATOR)) + ", [ref]$null, [ref]$null); "
                   "$f = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq 'Resolve-ReferenceFramePython' }, $true); "
                   "function Stop-Refused([string]$Code) { [Console]::Out.WriteLine(\"REFUSED=$Code\"); exit 21 }; "
                   f"$standIn = [pscustomobject]@{{ Source = {_q(str(stand_in))} }}; "
                   "function Get-Command { param([string]$Name, $CommandType, $ErrorAction) if ($Name -ceq 'py.exe') { return $standIn }; return $null }; "
                   "Invoke-Expression $f.Extent.Text; $r = @(Resolve-ReferenceFramePython); "
                   "Write-Output ('COUNT=' + $r.Count); if ($r.Count -ge 1) { Write-Output ('HEX=' + [Convert]::ToHexString([Text.Encoding]::UTF8.GetBytes([string]$r[0]))) }")
        # control: the stand-in starts the venv's interpreter, which reports the non-ASCII path, so a refusal below is the reading, not the stand-in
        control = subprocess.run(["cmd.exe", "/c", str(stand_in), "-3", "-I", "-S", "-c", "import sys; print(sys.executable.encode('utf-8').hex())"], capture_output=True, text=True)
        self.assertEqual(control.returncode, 0, control.stdout + control.stderr)
        self.assertIn("José", bytes.fromhex(control.stdout.strip()).decode("utf-8"), "control: the stand-in did not start the venv's interpreter")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command])
        self.assertNotIn("REFUSED=", proc.stdout, "adversary pass-17 A4: a working interpreter under a non-ASCII path was refused: " + proc.stdout)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        lines = {line.split("=", 1)[0]: line.split("=", 1)[1] for line in proc.stdout.splitlines() if "=" in line}
        self.assertEqual(lines.get("COUNT"), "1", proc.stdout)
        selected = bytes.fromhex(lines["HEX"]).decode("utf-8")
        actual = subprocess.run([str(venv / "Scripts" / "python.exe"), "-I", "-S", "-c", "import sys; print(sys.executable.encode('utf-8').hex())"],
                                capture_output=True, text=True).stdout.strip()
        self.assertEqual(selected, bytes.fromhex(actual).decode("utf-8"))
        self.assertIn("Jos\u00e9", selected)

    def test_a_startup_module_in_the_interpreters_own_site_packages_never_runs_in_the_generators_python(self) -> None:
        # adversary pass-14 A2 on 9a632fbb, its own input: -I does not turn site initialisation off, so a sitecustomize.py in the site-packages of a virtual
        # environment first on PATH ran in the validator, exited 7, and the valid spec was refused (REFERENCE_FRAME_GATE_SPEC_INVALID). Every Python the generator
        # starts now also runs with -S (no site module: no sitecustomize, no site-packages; the validator and the resolver use the standard library only).
        venv = self.tmp / "site-venv"
        if not (venv / "Scripts" / "python.exe").exists():
            subprocess.run([*_generator_python(), "-m", "venv", "--without-pip", str(venv)], check=True, capture_output=True)
        markers = self.tmp / "site-venv-markers"
        markers.mkdir(exist_ok=True)
        (venv / "Lib" / "site-packages" / "sitecustomize.py").write_text(
            f"import os, sys\nopen(os.path.join({str(markers)!r}, 'ran-%d' % os.getpid()), 'w').close()\n"
            "if len(sys.argv) == 2 and sys.argv[1].endswith('output_budget.py'):\n    raise SystemExit(7)\n", encoding="utf-8")
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        env["PATH"] = str(venv / "Scripts") + os.pathsep + os.environ.get("PATH", "")
        found = shutil.which("python.exe", path=env["PATH"])
        self.assertIsNotNone(found)
        self.assertEqual(os.path.normcase(os.path.realpath(found)), os.path.normcase(os.path.realpath(venv / "Scripts" / "python.exe")), "PATH does not pick the venv")
        # control: under -I -B the venv's startup module runs and aborts a validator-shaped call, so the assertions below are not vacuous
        control = subprocess.run([str(venv / "Scripts" / "python.exe"), "-I", "-B", "-c", "pass", str(ROOT / "tools" / "gates" / "output_budget.py")], capture_output=True, env=env)
        # (CPython 3.14 reports a SystemExit raised during site initialisation as exit 1, not its own code)
        self.assertNotEqual(control.returncode, 0, "control: the venv's startup module did not run, so this case proves nothing")
        self.assertIn(b"SystemExit", control.stderr, "control: the call failed for another reason, so this case proves nothing")
        for marker in markers.iterdir():
            marker.unlink()
        out = self.tmp / "site-venv.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID,
                     "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
        self.assertEqual([marker.name for marker in markers.iterdir()], [], "a Python process the generator started ran the interpreter's startup module")

    def test_the_generator_resolves_its_python_once_and_every_python_step_runs_that_interpreter(self) -> None:
        # adversary pass-14 A3 on 9a632fbb, its class: the clip resolver resolved Python a SECOND time, so a PATH changed between the git probe and the resolver
        # (from another runspace of the process) launched another interpreter beside an unprobed git. Python is now resolved once; the probe, the validator and
        # the resolver all run that one interpreter. (A fetch stays impossible for any git: GIT_ALLOW_PROTOCOL, pass-13 A3.)
        command = ("$ast = [System.Management.Automation.Language.Parser]::ParseFile(" + _q(str(GENERATOR)) + ", [ref]$null, [ref]$null); "
                   "$calls = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.GetCommandName() -ceq 'Resolve-ReferenceFramePython' }, $true)); "
                   "Write-Output ('CALLS=' + (@($calls | ForEach-Object { $_.Extent.StartLineNumber }) -join ','))")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        calls = [line.split("=", 1)[1] for line in proc.stdout.splitlines() if line.startswith("CALLS=")]
        self.assertEqual(len(calls), 1, proc.stdout)
        self.assertEqual(len(calls[0].split(",")), 1, f"Python is resolved at more than one generator line: {calls[0]}")

    def test_a_python_startup_module_on_the_callers_path_never_runs_in_the_generators_python(self) -> None:
        # adversary pass-13 A2 on c13b81b9, its own input and its class: the Python git probe ran isolated (-I), the clip resolver did not, so a sitecustomize.py
        # on the caller's PYTHONPATH ran in the resolver, set GIT_TRACE, and the resolver's git appended to that file while the resolver still succeeded. Every
        # Python process the generator starts (the version check, the probe, the validator, the resolver) now runs with -I, which ignores PYTHON* variables.
        site = self.tmp / "pythonpath-site"
        site.mkdir(exist_ok=True)
        markers = self.tmp / "pythonpath-markers"
        markers.mkdir(exist_ok=True)
        trace = self.tmp / "pythonpath-resolver-trace.txt"
        (site / "sitecustomize.py").write_text(
            f"import os\nopen(os.path.join({str(markers)!r}, 'ran-%d' % os.getpid()), 'w').close()\nos.environ['GIT_TRACE'] = {str(trace)!r}\n", encoding="utf-8")
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        env["PYTHONPATH"] = str(site)
        # control: the interpreter the generator picks loads this startup module from PYTHONPATH, so the assertions below are not vacuous
        control = subprocess.run([*_generator_python(), "-c", "pass"], capture_output=True, env=env)
        self.assertEqual(control.returncode, 0, control.stderr)
        self.assertNotEqual(list(markers.iterdir()), [], "control: the startup module never ran, so this case proves nothing")
        for marker in markers.iterdir():
            marker.unlink()
        out = self.tmp / "pythonpath.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID,
                     "-RepoRoot", str(self.repo), "-OutFile", str(out)], env=env)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)
        self.assertEqual([marker.name for marker in markers.iterdir()], [], "a Python process the generator started ran the caller's startup module")
        self.assertFalse(trace.exists(), "the resolver's git wrote a trace a Python startup module named")

    def test_a_git_that_ignores_the_no_lazy_fetch_variable_still_cannot_fetch_under_the_generators_git_environment(self) -> None:
        # adversary pass-13 A3 on c13b81b9, its class: the probes prove the git found AT PROBE TIME knows --no-lazy-fetch, but the git at that path can be
        # replaced by an older one (which ignores GIT_NO_LAZY_FETCH) before a later read, and that read then fetched a missing blob into a partial clone. The
        # generator's git environment now also allows NO transport (GIT_ALLOW_PROTOCOL, honoured since git 2.6.1, older than partial clone itself), so a lazy
        # fetch fails whatever git runs the read. The block is run AS IT STANDS in the generator; an older git is simulated by then removing GIT_NO_LAZY_FETCH,
        # which such a git ignores. A control proves the read fetches without the block.
        text = GENERATOR.read_text(encoding="utf-8")
        begin, end = "# --- GIT ENVIRONMENT (begin", "# --- GIT ENVIRONMENT (end) ---"
        self.assertEqual((text.count(begin), text.count(end)), (1, 1))
        block = text[text.index(begin):text.index(end)]
        if subprocess.run(["git", "--no-lazy-fetch", "version"], capture_output=True).returncode != 0:
            self.skipTest("this git predates --no-lazy-fetch (2.44): the presence check below could fetch")
        # the promisor side's settings come from HOME (the block removes GIT_CONFIG_GLOBAL and keeps HOME), so they hold under the block too
        home = self.tmp / "old-git-fetch-home"
        home.mkdir(exist_ok=True)
        (home / ".gitconfig").write_text("[uploadpack]\n\tallowFilter = true\n\tallowAnySHA1InWant = true\n", encoding="utf-8")
        env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        env["HOME"] = str(home)
        clone = self.tmp / "old-git-fetch-clone"
        subprocess.run(["git", "clone", "-q", "--depth", "1", "--single-branch", "--filter=blob:none", "--no-checkout", ROOT.as_uri(), str(clone)], check=True, env=env)
        if _git("rev-parse", "HEAD", cwd=clone).decode().strip() != self.head:
            self.skipTest("the shallow clone's HEAD is not this checkout's HEAD")
        blob = _git("rev-parse", "HEAD:tools/gates/output-budget.json", cwd=clone).decode().strip()

        def blob_present() -> bool:
            return subprocess.run(["git", "--no-lazy-fetch", "-C", str(clone), "cat-file", "-e", blob], capture_output=True, env=env).returncode == 0
        if blob_present():
            self.skipTest("the clone already holds the blob: this git did not make a partial clone")
        script = self.tmp / "old-git-fetch-read.ps1"
        script.write_text("$ErrorActionPreference = 'Stop'\n" + block + "\n[Environment]::SetEnvironmentVariable('GIT_NO_LAZY_FETCH', [NullString]::Value)\n"
                          f"$null = & git -C {_q(str(clone))} cat-file -p {blob} 2>&1\nexit $LASTEXITCODE\n", encoding="utf-8")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(script)], env=env)
        self.assertNotEqual(proc.returncode, 0, "a read under the generator's git environment returned a blob the partial clone lacks")
        self.assertFalse(blob_present(), "a git that ignores GIT_NO_LAZY_FETCH fetched the missing blob under the generator's git environment")
        # control: without the block, the same read fetches, so the assertions above are not vacuous
        control = subprocess.run(["git", "-C", str(clone), "cat-file", "-p", blob], capture_output=True, env=env)
        self.assertEqual(control.returncode, 0, control.stderr)
        self.assertTrue(blob_present(), "control: the read did not fetch without the block, so this case proves nothing")

    def test_an_inherited_git_repository_variable_never_redirects_what_the_generator_reads(self) -> None:
        # adversary pass-7 A5 on ecf8ffd5 (advisory, the same class as A2: the ambient git environment steering the generator's git): an inherited GIT_DIR sent
        # the default HEAD lookup, and every blob read after it, to another repository, and the job recorded that repository's commit as the tooling commit.
        # The generator removes git's repository-locating variables (git rev-parse --local-env-vars) from its own environment before it runs git.
        alternate = self.tmp / "gitdir-alternate"
        self.clone_fixture_repo(alternate, self.head)
        (alternate / "tools" / "gitdir-alternate-marker.txt").write_text("alternate\n", encoding="ascii")
        subprocess.run(["git", "-C", str(alternate), "add", "tools/gitdir-alternate-marker.txt"], check=True)
        subprocess.run(["git", "-C", str(alternate), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-m", "alternate"], check=True)
        alt_commit = _git("rev-parse", "HEAD", cwd=alternate).decode().strip()
        self.assertNotEqual(alt_commit, self.head)
        # adversary A1 on 43b899b6, its own inputs (the same class, another name): GIT_REDIRECT_STDOUT=off / NUL emptied git's output, so a valid repository's
        # HEAD read as unresolved. The generator now removes EVERY inherited GIT_* variable, not a list of names.
        for label, ambient in (("adversary-A5-git-dir", {"GIT_DIR": str(alternate / ".git")}),
                               ("git-dir-and-work-tree", {"GIT_DIR": str(alternate / ".git"), "GIT_WORK_TREE": str(alternate)}),
                               ("adversary-pass8-A1-redirect-stdout-off", {"GIT_REDIRECT_STDOUT": "off"}),
                               ("redirect-stdout-nul", {"GIT_REDIRECT_STDOUT": "NUL"})):
            with self.subTest(label=label):
                out = self.tmp / f"gitdir-{label}.job.ps1"
                proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                             "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(self.repo), "-OutFile", str(out)],
                            env={**os.environ, **ambient})
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                job = out.read_text(encoding="utf-8")
                self.assertIn(f"$ToolsCommit = '{self.head}'", job, "an inherited git variable redirected the default tooling commit")
                self.assertNotIn(alt_commit, job)

    def test_the_validator_gets_the_same_bytes_whatever_the_callers_output_encoding(self) -> None:
        # adversary A3 on dfa94523, its own input: with $OutputEncoding = [Text.Encoding]::Unicode in the calling session, the base64 piped to the validator went
        # out as UTF-16 and the valid committed spec was refused. The bytes are written to the validator's stdin as bytes, whatever the session's encoding.
        out = self.tmp / "outputencoding.job.ps1"
        command = (f"$OutputEncoding = [Text.Encoding]::Unicode; & {_q(str(GENERATOR))} -SourceCommit {self.head} -BuildManifestSha256 {MANIFEST_SHA} "
                   f"-ClipId {CLIP_ID} -RepoRoot {_q(str(self.repo))} -OutFile {_q(str(out))}; exit $LASTEXITCODE")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_JOB_EMITTED", proc.stdout)

    def test_a_change_to_the_job_s_own_code_changes_its_identity(self) -> None:
        # adversary A2 on dfa94523, its class: r3 started passing -PresentedFrames -1 and -DisableLookAssist:$false explicitly, so a job emitted before r3 (whose
        # capture used the script's default) and one emitted after it, with the same pins, captured differently under ONE identity, work tree and outbox. The
        # identity now carries a digest of the job's own code (the template and every fragment and embedded function in it), so any change to what the job does
        # is a new identity.
        clone = self.tmp / "jobcode-repo"
        self.clone_fixture_repo(clone, self.head)
        generator = clone / "tools" / "profiling" / "bachelor" / "reference-frame-runner-job.ps1"
        generator.write_bytes(GENERATOR.read_bytes())   # the generator under test, beside the modules it loads
        ids = []
        for label in ("as-is", "template-changed", "token-map-changed"):
            if label == "template-changed":
                text = generator.read_text(encoding="utf-8")
                anchor = "$captureCommand += \" -PlaybackProcessing '$PlaybackProcessing' -PresentedFrames $PresentedFrames\""
                self.assertEqual(text.count(anchor), 1, "mutation anchor vanished")
                generator.write_text(text.replace(anchor, anchor.replace("-PresentedFrames $PresentedFrames", "-PresentedFrames 0")), encoding="utf-8")
            if label == "token-map-changed":
                # adversary A3 on 43b899b6, its own input: the token map ran after the code was hashed, so a value it computes changed what the job does
                # (the start frame it passes) under the same identity; the identity now covers the whole emitted job but its own identity
                generator.write_bytes(GENERATOR.read_bytes())
                text = generator.read_text(encoding="utf-8")
                anchor = "START_FRAME = [string]$gateStartFrame"
                self.assertEqual(text.count(anchor), 1, "mutation anchor vanished")
                generator.write_text(text.replace(anchor, "START_FRAME = [string]($gateStartFrame + 1)"), encoding="utf-8")
            out = self.tmp / f"jobcode-{label}.job.ps1"
            proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(generator),
                         "-SourceCommit", self.head, "-ToolsCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(clone), "-OutFile", str(out)])
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            ids.append(self.identity_sha(out.read_text(encoding="utf-8")))
        self.assertEqual(len(set(ids)), len(ids), f"two generators whose jobs run different code gave their jobs one identity: {ids}")

    def test_the_canonical_validator_reads_the_committed_bytes_from_memory_and_never_from_a_path(self) -> None:
        # adversary A3 on cc0944cb (the reopen) and A6 (the import's bytecode write): the validator is handed the in-memory bytes on stdin, never a pathname,
        # and runs with -B, so it writes no __pycache__ into the generator's checkout
        text = GENERATOR.read_text(encoding="utf-8")
        calls = [line for line in text.splitlines() if "validate_spec(" in line and "o.load_json" in line]
        self.assertEqual(len(calls), 1, calls)
        self.assertIn("sys.stdin", calls[0])
        self.assertIn("'-B'", calls[0])
        self.assertNotIn("$specTemp", calls[0])
        self.assertNotIn("sys.argv[2]", calls[0])

    def test_a_refusal_is_typed_even_when_the_caller_turns_native_exit_codes_into_errors(self) -> None:
        # adversary A4 on cc0944cb, its own input: $PSNativeCommandUseErrorActionPreference = $true in the session that runs the generator made the validator's
        # non-zero exit throw before the typed exit-21 check. The generator pins the preference off for its own native calls.
        clone = self.tmp / "nativepref-repo"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/gates/output-budget.json"
        pristine = (clone / rel).read_text(encoding="utf-8")

        def expected_quality_2(spec, profile, clip):
            profile["expectedQualityMode"] = 2
        (clone / rel).write_bytes(self._spec_text(pristine, expected_quality_2))
        subprocess.run(["git", "-C", str(clone), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-a", "-m", "eq2"], check=True)
        out = self.tmp / "nativepref.job.ps1"
        command = (f"$PSNativeCommandUseErrorActionPreference = $true; $ErrorActionPreference = 'Stop'; & {_q(str(GENERATOR))} -SourceCommit {self.head} "
                   f"-BuildManifestSha256 {MANIFEST_SHA} -ClipId {CLIP_ID} -RepoRoot {_q(str(clone))} -OutFile {_q(str(out))}; exit $LASTEXITCODE")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command])
        self.refused(proc, "REFERENCE_FRAME_GATE_SPEC_INVALID")
        self.assertFalse(out.exists())

    def test_verify_only_accepts_the_pinned_bundle_and_writes_nothing(self) -> None:
        out = self.emitted_file("verify")
        before = set(self.tmp.iterdir())
        ran = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(out), "-VerifyOnly"])
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn("RESULT=VERIFY_ONLY_OK", ran.stdout)
        self.assertEqual(set(self.tmp.iterdir()), before)

    def test_a_tampered_bundle_is_refused_before_a_byte_is_written(self) -> None:
        out = self.emitted_file("tamper")
        job = out.read_text(encoding="utf-8")
        name, (sha, payload) = next(iter(self.bundle(job).items()))
        raw = bytearray(base64.b64decode(payload))
        raw[0] ^= 0x01
        forged = base64.b64encode(bytes(raw)).decode("ascii")
        out.write_text(job.replace(payload, forged, 1), encoding="utf-8")
        ran = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(out), "-VerifyOnly"])
        self.assertNotEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_FAILED STEP=bundleDecode", ran.stdout)
        self.assertIn(name, ran.stdout)

    # --- 2. consent -----------------------------------------------------------------------------------------------------------------------------
    def refused(self, proc: subprocess.CompletedProcess, code: str) -> None:
        self.assertEqual(proc.returncode, REFUSED_EXIT, proc.stdout + proc.stderr)
        self.assertIn(f"RESULT=REFERENCE_FRAME_JOB_REFUSED CODE={code}", proc.stdout)

    def offline_inputs(self, records: list | None, blankets: list | None = None) -> tuple[Path, Path]:
        consent = self.tmp / "consent.json"
        doc: dict = {"schema": CONSENT_SCHEMA, "records": records or []}
        if blankets is not None:
            doc["blanketRecords"] = blankets
        consent.write_text(json.dumps(doc), encoding="utf-8")
        table = self.tmp / "venues.json"
        shutil.copy(self.repo / "tools" / "profiling" / "dual-venue" / "venues.json", table)
        return consent, table

    def test_a_clip_with_no_consent_record_is_refused_with_a_typed_code_and_no_job_is_written(self) -> None:
        consent, table = self.offline_inputs(records=[])
        proc, out = self.generate("noconsent", "-OfflineTestMode", "-ConsentPath", str(consent), "-VenueTablePath", str(table))
        self.refused(proc, "VENUE_CLIP_CONSENT_ABSENT")
        self.assertFalse(out.exists(), "a refused clip must not leave a job behind")

    def test_a_broken_consent_file_fails_closed_with_its_own_code(self) -> None:
        consent = self.tmp / "broken-consent.json"
        consent.write_text("{ not json", encoding="utf-8")
        _, table = self.offline_inputs(records=[])
        proc, out = self.generate("brokenconsent", "-OfflineTestMode", "-ConsentPath", str(consent), "-VenueTablePath", str(table))
        self.refused(proc, "VENUE_CLIP_CONSENT_INVALID")
        self.assertFalse(out.exists())

    def test_a_tracked_fixture_is_refused_by_the_length_gate_never_played(self) -> None:
        proc, out = self.generate("fixture", clip_id="tiny_dual_iso")
        self.assertEqual(proc.returncode, REFUSED_EXIT, proc.stdout + proc.stderr)
        self.assertRegex(proc.stdout, r"RESULT=REFERENCE_FRAME_JOB_REFUSED CODE=FIXTURE_REFUSED_[A-Z_]+")
        self.assertFalse(out.exists())

    def test_the_committed_blanket_record_admits_the_clip_and_the_consent_file_is_never_written(self) -> None:
        consent = self.repo / "tools" / "profiling" / "dual-venue" / "venue-clip-consent.json"
        before = hashlib.sha256(consent.read_bytes()).hexdigest()
        job = self.emitted("blanket", fresh=True)
        self.assertIn("$AdmissionMode = 'production'", job)
        self.assertEqual(hashlib.sha256(consent.read_bytes()).hexdigest(), before)
        self.assertEqual(_git("status", "--porcelain", cwd=self.repo).decode().strip(), "", "the generator dirtied the repository")

    def test_an_offline_test_job_can_never_run(self) -> None:
        owner = {"venue": "bachelor", "clipId": CLIP_ID, "ownerLine": f"CLIP bachelor: {CLIP_ID}",
                 "ownerLineSha256": hashlib.sha256(f"CLIP bachelor: {CLIP_ID}".encode()).hexdigest(),
                 "recordedUtc": "2026-10-01T22:20:00Z", "recordedBy": "owner"}
        consent, table = self.offline_inputs(records=[owner])
        proc, out = self.generate("offline", "-OfflineTestMode", "-ConsentPath", str(consent), "-VenueTablePath", str(table))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        job = out.read_text(encoding="utf-8")
        self.assertIn("$AdmissionMode = 'offline-test'", job)
        ran = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(out)])
        self.assertNotEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn("OFFLINE_TEST_JOB_REFUSED", ran.stdout)

    def test_the_test_seams_are_closed_in_production(self) -> None:
        consent, table = self.offline_inputs(records=[])
        proc, out = self.generate("seam", "-ConsentPath", str(consent))
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("TEST_SEAM_IN_PRODUCTION", proc.stdout + proc.stderr)
        self.assertFalse(out.exists())

    def test_a_clip_the_gate_spec_does_not_name_has_no_gate_frame_and_is_refused(self) -> None:
        proc, out = self.generate("notingate", clip_id="M99-9999")
        self.refused(proc, "REFERENCE_FRAME_CLIP_NOT_IN_GATE_SPEC")
        self.assertFalse(out.exists())

    # --- r4 (CoS 81b6c553 P2): a profile the job cannot apply is refused, never recorded and silently dropped ------------------------------------
    def test_a_gate_profile_that_needs_a_committed_receipt_is_refused_before_any_job_is_written(self) -> None:
        # compare-output-budget.ps1 hands a receipt profile spec.receipt.path; this job carries no receipt to the capture (the capture script has
        # no -Receipt), so such a job would record a profile it cannot run under. Refused, typed, until receipt transport exists.
        spec = json.loads(_git("show", f"{self.head}:tools/gates/output-budget.json"))
        receipt_profiles = [p["id"] for p in spec["profiles"] if p.get("playbackProcessing") == "receipt" or "receipt" in p]
        self.assertIn("committed_receipt", receipt_profiles, "the spec no longer names a receipt profile: this assertion is stale")
        for profile_id in receipt_profiles:
            proc, out = self.generate(f"receipt-{profile_id}", "-GateProfile", profile_id)
            self.refused(proc, "REFERENCE_FRAME_RECEIPT_PROFILE_UNSUPPORTED")
            self.assertFalse(out.exists(), f"{profile_id}: a refused receipt profile left a job behind")

    def test_every_step_code_names_one_step_and_the_receipt_refusal_has_its_own(self) -> None:
        job = self.emitted("stepcodes")
        pairs = set(re.findall(r"Complete-Failed (\d+) '(\w+)'", job))
        by_code: dict[int, set[str]] = {}
        by_step: dict[str, set[int]] = {}
        for code, step in pairs:
            by_code.setdefault(int(code), set()).add(step)
            by_step.setdefault(step, set()).add(int(code))
        self.assertEqual({c: s for c, s in by_code.items() if len(s) > 1}, {}, "two steps share an exit code")
        self.assertEqual({s: c for s, c in by_step.items() if len(c) > 1}, {}, "one step exits with two codes")
        self.assertEqual(by_step.get("receiptProfile"), {226}, sorted(pairs))
        self.assertNotIn(226, re.findall(r"\bexit (\d+)", _git("show", f"{self.head}:{CLOSURE[0]}").decode("utf-8")))

    # --- r4 i1: the job's identity is its effective configuration -----------------------------------------------------------------------------------
    @staticmethod
    def job_id(job: str) -> str:
        found = re.findall(r"(?m)^\$JobId = '([^']+)'$", job)
        assert len(found) == 1, found
        return found[0]

    def test_two_jobs_that_differ_only_in_gate_profile_spec_or_a_capture_parameter_get_distinct_identities(self) -> None:
        base = self.emitted("ident-base")
        self.assertIn('$Work = Join-Path $AgentRoot "work\\$JobId"', base)
        self.assertIn('$Pub = Join-Path $AgentRoot "outbox\\$JobId.artifacts"', base)
        # Six independent generator launches (each a pwsh start plus git reads). They share no output file, so they run concurrently: the wall
        # time of this case is the slowest launch, not their sum. Every launch is still asserted below, on its own result.
        def spec_clone_launch(label: str, profile: str) -> tuple[subprocess.CompletedProcess, Path]:
            clone = self.tmp / "ident-repo"   # a tooling commit whose spec differs (same closure bytes, so the bundle digest is unchanged)
            out = self.tmp / f"ident-{label}.job.ps1"
            proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                         "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-GateProfile", profile,
                         "-RepoRoot", str(clone), "-OutFile", str(out)])
            return proc, out

        def make_spec_clone() -> None:
            clone = self.tmp / "ident-repo"
            self.clone_fixture_repo(clone, self.head)
            spec_path = clone / "tools" / "gates" / "output-budget.json"
            spec = json.loads(spec_path.read_text(encoding="utf-8"))
            alt = dict(next(p for p in spec["profiles"] if p["id"] == "wb_locked"), id="wb_locked_alt")   # a second profile id identical in content
            spec["profiles"].append(alt)
            spec_path.write_text(json.dumps(spec, indent=2) + "\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(clone), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-a", "-m", "spec"], check=True)

        def clone_then_launch(label: str, profile: str, ready: concurrent.futures.Future) -> tuple[subprocess.CompletedProcess, Path]:
            ready.result()
            return spec_clone_launch(label, profile)

        with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
            clone_ready = pool.submit(make_spec_clone)
            again = pool.submit(self.emitted, "ident-again", fresh=True)
            plain = {label: pool.submit(self.generate, f"ident-{label}", *extra)
                     for label, extra in (("seconds", ("-Seconds", "31")), ("frames", ("-PresentedFrames", "10")))}
            cloned = {label: pool.submit(clone_then_launch, label, profile, clone_ready)
                      for label, profile in (("spec", "wb_locked"), ("profile", "wb_locked_alt"))}
            clone_ready.result()
            # the same configuration is the same job (a resubmission retries the same work and outbox names)
            self.assertEqual(self.job_id(again.result()), self.job_id(base))
            ids = {"base": self.job_id(base)}
            for label, future in plain.items():
                proc, out = future.result()
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                ids[label] = self.job_id(out.read_text(encoding="utf-8"))
            for label, future in cloned.items():
                proc, out = future.result()
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                job = out.read_text(encoding="utf-8")
                self.assertEqual(self.bundle(job), self.bundle(base), "the closure changed: this case no longer isolates the spec")
                ids[label] = self.job_id(job)
        self.assertEqual(len(set(ids.values())), len(ids), ids)

    # --- 3. the gate profile reaches the capture command line --------------------------------------------------------------------------------------
    def test_the_gate_profile_reaches_the_capture_command_line_in_the_job(self) -> None:
        spec = json.loads(_git("show", f"{self.head}:tools/gates/output-budget.json"))
        profile = next(p for p in spec["profiles"] if p["id"] == "wb_locked")
        clip = next(c for c in spec["clips"] if c["id"] == CLIP_ID)
        self.assertTrue(profile["disableLookAssist"])
        job = self.emitted()
        # the profile's values are baked from the committed spec ...
        self.assertIn(f"$StartFrame = {int(clip['startFrame'])}", job)
        self.assertIn(f"$PlaybackProcessing = '{profile['playbackProcessing']}'", job)
        self.assertIn(f"$QualityMode = '{profile['qualityMode']}'", job)
        self.assertIn("$DisableLookAssist = $true", job)
        # ... and are the arguments of the one capture invocation
        invocation = next(line.strip() for line in job.splitlines() if line.strip().startswith("$captureCommand =") and "-Exe" in line)
        self.assertIn("-StartFrame $StartFrame", invocation)
        self.assertIn("-ProfileId $GateProfileId", invocation)
        block = job[job.index(invocation):job.index("$captureOutput =")]
        # r3 (adversary A2 on cc0944cb): each recorded value is passed explicitly, the switch with its value and the processing mode even when it is ''
        for needle in ("' -DisableLookAssist:$true'", "' -DisableLookAssist:$false'", "-PlaybackProcessing '$PlaybackProcessing'", "-PresentedFrames $PresentedFrames",
                       "MLVAPP_PLAYBACK_QUALITY_MODE"):
            self.assertIn(needle, block)
        for omitted_when in ("if ($PlaybackProcessing -ne '')", "if ($PresentedFrames -ge 0)", "if ($DisableLookAssist) { $captureCommand"):
            self.assertNotIn(omitted_when, block, "a recorded value is still left to the capture script's default")
        # the one capture invocation runs the script out of the verified bundle, never a copy found on the venue
        self.assertIn("$bundleCapture = Join-Path $BundleDir 'capture-reference-frame.ps1'", job)

    # --- REFERENCE-FRAME-GPU-PLAYBACK-RECON-ARG-1: a capture with GPU playback recon ON, chosen by a generator parameter ---------------------------
    # The gate profiles live in tools/gates/output-budget.json, whose validator (tools/gates/output_budget.py) accepts exactly the eight profile
    # keys it knows and requires every (clip, profile) pair, so a profile cannot carry the setting without changing the canonical gate. The
    # setting is therefore a parameter of this generator, composed with any profile, and (like -Seconds) part of the job's identity.
    RECON_ENV_NAMES = ("MLVAPP_GPU_PLAYBACK_RECON", "MLVAPP_GPU_PLAYBACK_RECON_BACKEND", "MLVAPP_GPU_PLAYBACK_RECON_DLL")

    @staticmethod
    def capture_block(job: str) -> str:
        invocation = next(line.strip() for line in job.splitlines() if line.strip().startswith("$captureCommand =") and "-Exe" in line)
        return job[job.index(invocation):job.index("$captureOutput =")]

    @staticmethod
    def identity_sha(job: str) -> str:
        found = re.findall(r"(?m)^\$JobIdentitySha256 = '([0-9a-f]{64})'$", job)
        assert len(found) == 1, found
        return found[0]

    def generate_job(self, name: str, *extra: str) -> str:
        proc, out = self.generate(name, *extra)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return out.read_text(encoding="utf-8")

    def test_gpu_playback_recon_on_emits_the_recon_env_at_the_capture_call(self) -> None:
        job = self.generate_job("recon-on", "-GpuPlaybackRecon", "on")
        self.assertIn("$GpuPlaybackRecon = 'on'", job)
        block = self.capture_block(job)
        for name in self.RECON_ENV_NAMES:
            self.assertIn(name, block, f"{name} does not reach the capture command")
        self.assertIn("MLVAPP_GPU_PLAYBACK_RECON = '1'", block)
        self.assertIn("MLVAPP_GPU_PLAYBACK_RECON_BACKEND = 'cuda'", block)
        # the DLL is the one the job deployed beside the exe, never a path typed by the caller
        self.assertIn("$reconDll", block)
        # the profile's own quality mode still rides the same -ExtraEnv (the capture script takes ONE hashtable)
        self.assertIn("MLVAPP_PLAYBACK_QUALITY_MODE", block)
        self.assertEqual(block.count("-ExtraEnv"), 1, block)

    def test_the_default_is_off_and_emits_no_recon_on_text(self) -> None:
        # REFERENCE-FRAME-OFF-JOB-AMBIENT-RECON-ENV-1: 'off' now declares itself and sets the recon off for its app child (the one recon variable it emits,
        # at '0'); none of the 'on' machinery (backend, DLL, the evidence gate, staging) is emitted
        default = self.emitted()
        explicit_off = self.generate_job("recon-off", "-GpuPlaybackRecon", "off")
        self.assertEqual(default, explicit_off, "an explicit 'off' is not the default job")
        self.assertIn("$GpuPlaybackRecon = 'off'", default)
        # r3 (adversary A5 on cc0944cb): the off value twice, in the -ExtraEnv request and in the job's own process environment, and (r19) the scrub's keep
        # list names the switch the job set in its own process once more; nothing else
        self.assertEqual(re.findall(r"MLVAPP_GPU_PLAYBACK_RECON\w*", default), ["MLVAPP_GPU_PLAYBACK_RECON"] * 3, "an 'off' job emits recon text beyond the off value")
        for on_only in ("$GpuPlaybackRecon = 'on'", "$reconEvidence", "capture-staging", "$reconDllLiteral"):
            self.assertNotIn(on_only, default)
        self.assertIn("MLVAPP_PLAYBACK_QUALITY_MODE = '$QualityMode'", self.capture_block(default))

    def test_the_default_job_keeps_the_exact_text_around_every_recon_seam(self) -> None:
        # The 'on'-only recon fragments enter the template through tokens that expand to nothing when off. A token that eats or adds one character (a space
        # after `=`, a line break) changes every default job, so each seam's surrounding text is pinned. REFERENCE-FRAME-OFF-JOB-AMBIENT-RECON-ENV-1 changed
        # three of them on purpose (the declaration, the ExtraEnv block that now sets the recon off, the result.json parameter); the rest are the base's.
        default = self.emitted()
        # (read_text turns the file's CRLF into LF, so the seams are written with LF)
        for seam in ("$DisableLookAssist = $true\n$GpuPlaybackRecon = 'off'\n$Seconds = 30\n",
                     # r3: the explicit arguments (adversary A2 on cc0944cb) and the off values in the job's own process (adversary A5 on cc0944cb)
                     "$captureCommand += \" -PlaybackProcessing '$PlaybackProcessing' -PresentedFrames $PresentedFrames\"\n"
                     "        $extraEnvPairs = @(\"MLVAPP_GPU_PLAYBACK_RECON = '0'\", \"MLVAPP_GPU_EXPORT = '0'\")\n"
                     "        if ($QualityMode -ne '') { $extraEnvPairs = @(\"MLVAPP_PLAYBACK_QUALITY_MODE = '$QualityMode'\") + $extraEnvPairs }\n"
                     "        $captureCommand += \" -ExtraEnv @{ $($extraEnvPairs -join '; ') }\"\n"
                     "        # 'off' is set in this process too, so the capture and the app inherit it whatever the capture does with the hashtable (adversary A5 on cc0944cb)\n"
                     "        $env:MLVAPP_GPU_PLAYBACK_RECON = '0'\n        $env:MLVAPP_GPU_EXPORT = '0'\n",
                     # r4 (adversary A1 on ecf8ffd5): every other inherited MLVAPP_* variable is removed before the app starts. r14-r17 (r13 pass-2 A1 on b3b1a1c5 and
                     # its successors), r18 (r17 pass A1 on 204ef128; r18 pass A1, A2 on 9bf0733a): the capture runs ONCE, inheriting the names, so its own guard
                     # judges them in its own scope and every exit is its own; the scrub runs inside it, once, at line breakpoints after its guard statement (the
                     # lines are the generator's, test_the_off_capture_scrubs_inside_itself_right_after_its_guard). r19 (r19 pass A1, A2, A3 on d83e92e5): what the
                     # capture wrote is SEEN, never guessed: every inherited name but the CI-fixture guard and the two switches this job set holds a placeholder
                     # until the guard statement, which gets the inherited value back for each name the capture left alone; after it each one put back and
                     # unchanged is removed; the Start-Process breakpoint refuses only between the two
                     "        $scrubKeep = @('MLVAPP_HUB_PLAYBACK_CI_FIXTURE', 'MLVAPP_GPU_PLAYBACK_RECON', 'MLVAPP_GPU_EXPORT')\n"
                     "        $captureCommand = ('$global:ReferenceFrameScrubKeep = @(' + (@($scrubKeep | ForEach-Object { \"'$_'\" }) -join ', ') + '); ' +\n"
                     "            '$global:ReferenceFrameScrubInherited = @{}; $global:ReferenceFrameScrubPlaceholder = @{}; $global:ReferenceFrameScrubRestored = @(); ' +\n"
                     "            'foreach ($n in @([Environment]::GetEnvironmentVariables().Keys)) { if (([string]$n).StartsWith(''MLVAPP_'', [StringComparison]::OrdinalIgnoreCase) -and ' +\n"
                     "            '-not ($global:ReferenceFrameScrubKeep -contains [string]$n)) { $global:ReferenceFrameScrubInherited[[string]$n] = "
                     "[string][Environment]::GetEnvironmentVariable([string]$n); ' +\n"
                     "            '$global:ReferenceFrameScrubPlaceholder[[string]$n] = ''REFERENCE_FRAME_INHERITED_'' + [Guid]::NewGuid().ToString(''N''); ' +\n"
                     "            '[Environment]::SetEnvironmentVariable([string]$n, $global:ReferenceFrameScrubPlaceholder[[string]$n]) } }; ' +\n"
                     "            '$null = Set-PSBreakpoint -Script ''' + $bundleCapture.Replace(\"'\", \"''\") + ''' -Line (",
                     ") -Action { if ($null -eq $global:ReferenceFrameScrubGuardStarted) { ' +\n"
                     "            '$global:ReferenceFrameScrubGuardStarted = $true; foreach ($n in @($global:ReferenceFrameScrubInherited.Keys)) { ' +\n"
                     "            'if ([string]::Equals([string][Environment]::GetEnvironmentVariable($n), $global:ReferenceFrameScrubPlaceholder[$n], [StringComparison]::Ordinal)) { ' +\n"
                     "            '[Environment]::SetEnvironmentVariable($n, $global:ReferenceFrameScrubInherited[$n]); $global:ReferenceFrameScrubRestored += $n } } } }; ' +\n",
                     ") -Action { if ($null -eq $global:ReferenceFrameScrubDone) { ' +\n"
                     "            '$global:ReferenceFrameScrubDone = $true; foreach ($n in @($global:ReferenceFrameScrubRestored)) { ' +\n"
                     "            'if ([string]::Equals([string][Environment]::GetEnvironmentVariable($n), $global:ReferenceFrameScrubInherited[$n], [StringComparison]::Ordinal)) { ' +\n"
                     "            '[Environment]::SetEnvironmentVariable($n, [NullString]::Value) } } } }; ' +\n"
                     "            '$null = Set-PSBreakpoint -Command Start-Process -Action { if ($null -ne $global:ReferenceFrameScrubGuardStarted -and $null -eq $global:ReferenceFrameScrubDone) { ' +\n"
                     "            '[Console]::Out.WriteLine(''CAPTURE: REFUSED - REFERENCE_FRAME_SCRUB_NOT_DONE_BEFORE_LAUNCH''); [Console]::Out.Flush(); [Environment]::Exit(231) } }; ' + $captureCommand)\n"
                     "        # FAIL CLOSED",
                     "    $captureOutput = @(& pwsh -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command $captureCommand 2>&1 | ForEach-Object { \"$_\" })\n"
                     "    $captureRc = $LASTEXITCODE\n",
                     "if ($captureRc -ne 0 -and ($captureRc -lt 1 -or $captureRc -gt 199)) { $captureRc = 199 }\n$viewsChanged = ($captureRc -eq 0 -and -not $viewsIntactAfterCapture)\n",
                     "$candidateInvalidMarker = $null\n$candidateQuarantined = $null\nif ($viewsChanged -and (Test-Path -LiteralPath $candidatePath -PathType Leaf)) {\n",
                     "captureParameters = [ordered]@{ seconds = $Seconds; presentedFrames = $PresentedFrames; gpuPlaybackRecon = $GpuPlaybackRecon }\n",
                     "footageView = [ordered]@{ mode = $ownerViewMode; intactAfterCapture = $viewsIntactAfterCapture }\n    stagedOnHost = ",
                     # r5: the 225 path's parse and stamp lines (the object-root guard is an 'on'-only token between them)
                     "$candidateDoc = [IO.File]::ReadAllText($candidatePath) | ConvertFrom-Json\n        $candidateDoc | Add-Member -NotePropertyName status -NotePropertyValue 'invalid' -Force\n"):
            with self.subTest(seam=seam[:60]):
                self.assertIn(seam, default)

    def test_the_default_off_job_sets_the_recon_off_value_for_the_app_child_in_its_one_extra_env(self) -> None:
        # REFERENCE-FRAME-OFF-JOB-AMBIENT-RECON-ENV-1: an ambient MLVAPP_GPU_PLAYBACK_RECON can never reach an 'off' capture
        block = self.capture_block(self.emitted())
        self.assertIn("MLVAPP_GPU_PLAYBACK_RECON = '0'", block)
        self.assertIn("MLVAPP_GPU_EXPORT = '0'", block)   # adversary A1 on fb67a3b2: the raw worker's own GPU recon switch
        self.assertEqual(block.count("-ExtraEnv"), 1, block)
        # r3 (adversary A5 on cc0944cb): and set in the job's own process, which the capture and the app inherit whatever the capture does with the hashtable
        self.assertIn("$env:MLVAPP_GPU_PLAYBACK_RECON = '0'\n        $env:MLVAPP_GPU_EXPORT = '0'", block)
        self.assertIn("MLVAPP_PLAYBACK_QUALITY_MODE = '$QualityMode'", block)
        for on_only in ("MLVAPP_GPU_PLAYBACK_RECON = '1'", "MLVAPP_GPU_PLAYBACK_RECON_BACKEND", "MLVAPP_GPU_PLAYBACK_RECON_DLL", "$reconDll"):
            self.assertNotIn(on_only, block)
        # and the identity of an 'off' job names it, so a fixed 'off' job never shares a work tree or an outbox with one that may have inherited the recon
        self.assertIn('$identityLines += "gpuPlaybackRecon=$GpuPlaybackRecon"', GENERATOR.read_text(encoding="utf-8"))

    def test_the_job_identity_differs_between_recon_on_and_off(self) -> None:
        off = self.emitted()
        on = self.generate_job("recon-on-ident", "-GpuPlaybackRecon", "on")
        self.assertNotEqual(self.identity_sha(on), self.identity_sha(off))
        self.assertNotEqual(self.job_id(on), self.job_id(off), "a GPU-recon job shares a work tree and an outbox name with a CPU one")

    def test_a_recon_on_job_records_the_setting_in_result_json(self) -> None:
        on = self.generate_job("recon-on-result", "-GpuPlaybackRecon", "on")
        self.assertRegex(on, r"captureParameters = \[ordered\]@\{[^}\r\n]*gpuPlaybackRecon = \$GpuPlaybackRecon")

    def test_the_recon_on_job_gates_the_candidate_on_the_apps_gpu_summary_and_the_header_names_its_step_code(self) -> None:
        on = self.generate_job("recon-on-evidence", "-GpuPlaybackRecon", "on")
        self.assertIn(r"playback_smoke\.gpu_summary session=", on)
        self.assertIn("$StepLog['reconEvidence']", on)
        self.assertNotIn("gpu_summary", self.emitted(), "the default job reads the gpu summary: its text changed")
        self.assertNotIn("reconEvidence", self.emitted())
        header = GENERATOR.read_text(encoding="utf-8").split("[CmdletBinding()]", 1)[0]
        self.assertRegex(header, r"228 reconEvidence")
        steps = re.findall(r"(\d{3}) (\w+)", header[header.index("The EMITTED job"):])
        codes = [code for code, _ in steps]
        self.assertEqual(len(codes), len(set(codes)), f"two documented steps share a code: {steps}")

    def test_both_record_reads_of_the_recon_gate_start_at_the_record_start_in_the_emitted_job(self) -> None:
        # adversary A1 on 973b6efa: a record is read only where it STARTS the line, after the app's [utc] [LEVEL] [0x<thread>] prefix. The summary-session read
        # is anchored too (a forged 'playback_smoke.summary session=9 ' inside another record's text must not move the measured session). That forgery cannot
        # be run end to end -- the capture's own receipt oracle refuses such a log first (exit 43) -- so the anchor is pinned as text; the gpu_summary forgery
        # runs end to end in EmittedJobOnAFixtureAgentRootTests.
        on = self.generate_job("recon-on-anchor", "-GpuPlaybackRecon", "on")
        self.assertIn(r"$reconRecordStart = '^(?:\[[^\]]*\] ){0,3}'", on)
        self.assertIn(r"[regex]::Match($reconLine, $reconRecordStart + 'playback_smoke\.summary session=([0-9]+) ')", on)
        self.assertIn(r"[regex]::Match($reconLine, $reconRecordStart + 'playback_smoke\.gpu_summary session=' + $reconSession + ' (?<rest>.*)$')", on)

    def test_the_object_root_guard_is_emitted_for_both_stamps_of_an_on_job_and_for_neither_of_an_off_job(self) -> None:
        # adversary A1 on ac80ede1 / A2 on 01ba7f33: the guard is an 'on'-only fragment, so the default job's text is the base's
        on = self.generate_job("recon-on-objroot", "-GpuPlaybackRecon", "on")
        self.assertEqual(on.count("MANIFEST_ROOT_NOT_AN_OBJECT"), 2, "the 228 stamp and the 225 stamp each need the guard")
        self.assertIn("$candidateDoc -isnot [System.Management.Automation.PSCustomObject]", on)
        self.assertIn("$reconDoc -isnot [System.Management.Automation.PSCustomObject]", on)
        self.assertNotIn("MANIFEST_ROOT_NOT_AN_OBJECT", self.emitted())

    def test_an_on_job_whose_agent_root_lies_inside_an_outbox_is_refused_and_an_off_job_is_not(self) -> None:
        # adversary A1 on 01ba7f33: the staging directory is under <AgentRoot>\work, which is only "outside every outbox" if the root is not inside one.
        # r6: the venue-table equality check refuses these first in production; the outbox string rule is the SECOND NET, reached under -OfflineTestMode
        # (the one seam that lets an 'on' job name a root the table does not hold).
        for label, root in (("nested", r"C:\mlvtmp\mlv-agent\outbox\nested-agent"), ("top", r"C:\outbox"), ("cased", r"C:\mlvtmp\mlv-agent\OutBox"), ("last", r"C:\mlvtmp\agent\outbox")):
            with self.subTest(root=root):
                proc, out = self.generate(f"recon-outbox-{label}", "-OfflineTestMode", "-GpuPlaybackRecon", "on", "-AgentRoot", root)
                self.refused(proc, "REFERENCE_FRAME_GPU_RECON_AGENTROOT_IN_OUTBOX")
                self.assertFalse(out.exists(), "a refused job wrote a file")
        for label, root in (("off", r"C:\mlvtmp\mlv-agent\outbox\nested-agent"), ("neighbour", r"C:\mlvtmp\outboxes\agent")):
            with self.subTest(allowed=root):
                extra = ("-AgentRoot", root) if label == "off" else ("-OfflineTestMode", "-GpuPlaybackRecon", "on", "-AgentRoot", root)
                proc, _out = self.generate(f"recon-outbox-ok-{label}", *extra)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    # --- r6 (hub ruling, option a): an 'on' job's agent root EQUALS the committed venue table's agentRoot ------------------------------------------
    # Three adversary passes found three spellings of one class ("the agent root is inside an outbox": array root, outbox\nested, trailing-dot
    # `outbox.`), because a string rule describes what a path LOOKS like and Windows has more spellings of one directory than any rule lists (trailing
    # dot or space, 8.3 names, case). An equality check against the committed table names the one root an 'on' job may stage under, so every spelling
    # of "somewhere else" is the same refusal and none needs its own rule.
    NOT_VENUE_ROOT = "REFERENCE_FRAME_GPU_RECON_AGENTROOT_NOT_VENUE_ROOT"

    def test_an_on_job_must_name_the_committed_venue_agent_root_whatever_the_spelling_of_the_other_root(self) -> None:
        for label, root in (
            ("nested", r"C:\mlvtmp\mlv-agent\outbox\nested-agent"),     # pass 7
            ("dotcomponent", r"C:\mlvtmp\mlv-agent\outbox.\rf"),        # pass 8 (trailing-dot component)
            ("dotlast", r"C:\mlvtmp\mlv-agent\outbox."),                # trailing dot, last component
            ("spacecomponent", r"C:\mlvtmp\mlv-agent\outbox \rf"),      # trailing space
            ("outboxtop", r"C:\mlvtmp\mlv-agent\outbox"),               # the outbox itself (the array-root pass's directory)
            ("short83", r"C:\mlvtmp\mlv-agent\OUTBOX~1\rf"),            # an 8.3-shaped name
            ("shortroot", r"C:\MLVTMP~1\mlv-agent"),                    # an 8.3 spelling of the table's own root
            ("caseonly", r"C:\mlvtmp\MLV-AGENT"),                       # a case-only difference
            ("subdir", r"C:\mlvtmp\mlv-agent\sub"),                     # a child of the table root
            ("parent", "C:\\mlvtmp"),                                   # a parent of the table root
            ("doubleslash", "C:\\mlvtmp\\\\mlv-agent"),                # a doubled separator inside
            ("otherven", r"G:\Temp\mlv-gpu-profile\agent"),             # the OTHER venue's root, on a bachelor job
            ("elsewhere", r"C:\elsewhere"),
        ):
            with self.subTest(root=root):
                proc, out = self.generate(f"recon-notvenue-{label}", "-GpuPlaybackRecon", "on", "-AgentRoot", root)
                self.refused(proc, self.NOT_VENUE_ROOT)
                self.assertFalse(out.exists(), "a refused job wrote a file")

    def test_an_on_job_on_the_venue_root_is_accepted_with_or_without_a_trailing_separator_and_an_off_job_names_any_root(self) -> None:
        for label, root in (("exact", r"C:\mlvtmp\mlv-agent"), ("trailing", "C:\\mlvtmp\\mlv-agent\\"), ("trailing2", "C:\\mlvtmp\\mlv-agent\\\\")):
            with self.subTest(root=root):
                proc, _out = self.generate(f"recon-venue-ok-{label}", "-GpuPlaybackRecon", "on", "-AgentRoot", root)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        proc, _out = self.generate("recon-venue-ok-default", "-GpuPlaybackRecon", "on")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        ultra, _out = self.generate("recon-venue-ok-ultra", "-GpuPlaybackRecon", "on", "-Venue", "ultra-magnus", "-AgentRoot", r"G:\Temp\mlv-gpu-profile\agent")
        self.assertEqual(ultra.returncode, 0, ultra.stdout + ultra.stderr)
        crossed, _out = self.generate("recon-venue-crossed", "-GpuPlaybackRecon", "on", "-Venue", "ultra-magnus", "-AgentRoot", r"C:\mlvtmp\mlv-agent")
        self.refused(crossed, self.NOT_VENUE_ROOT)
        off, _out = self.generate("recon-venue-off", "-AgentRoot", r"C:\elsewhere")
        self.assertEqual(off.returncode, 0, off.stdout + off.stderr)

    def test_the_offline_test_seam_is_the_only_way_an_on_job_names_a_root_the_table_does_not_hold(self) -> None:
        proc, out = self.generate("recon-seam", "-OfflineTestMode", "-GpuPlaybackRecon", "on", "-AgentRoot", r"C:\elsewhere")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("ADMISSION=offline-test", proc.stdout)
        # the seam does not widen the second net: an outbox root is still refused under it
        bad, _out = self.generate("recon-seam-outbox", "-OfflineTestMode", "-GpuPlaybackRecon", "on", "-AgentRoot", r"C:\elsewhere\outbox\rf")
        self.refused(bad, "REFERENCE_FRAME_GPU_RECON_AGENTROOT_IN_OUTBOX")
        # no new switch: the generator's own parameter block holds the one switch it had
        text = GENERATOR.read_text(encoding="utf-8")
        params = text[text.index("[CmdletBinding()]"):text.index("$ErrorActionPreference = 'Stop'")]
        self.assertEqual(re.findall(r"\[switch\]\$(\w+)", params), ["OfflineTestMode"], "the seam must be the existing -OfflineTestMode, not a new switch")

    def test_the_recon_equality_rule_is_documented_in_the_generator_header(self) -> None:
        header = GENERATOR.read_text(encoding="utf-8").split("[CmdletBinding()]", 1)[0]
        self.assertIn("REFERENCE_FRAME_GPU_RECON_AGENTROOT_NOT_VENUE_ROOT", header)

    def test_a_recon_value_other_than_off_or_on_is_refused_with_a_typed_code_and_no_job_is_written(self) -> None:
        for label, value in (("yes", "yes"), ("upper", "ON"), ("one", "1"), ("empty", "")):
            proc, out = self.generate(f"recon-bad-{label}", "-GpuPlaybackRecon", value)
            self.refused(proc, "REFERENCE_FRAME_GPU_PLAYBACK_RECON_INVALID")
            self.assertFalse(out.exists(), f"{value!r}: a refused value left a job behind")

    def test_a_recon_value_that_equals_off_or_on_only_under_a_culture_compare_is_refused(self) -> None:
        # adversary A1 on d9f7baaa: PowerShell's -cnotin / -ceq compare culture-aware and ignore a zero-width character, so 'off'+U+200B passed the check
        # and its raw spelling reached the identity and result.json. The check is ordinal: only the exact bytes 'off' and 'on' are accepted.
        for label, value in (("off-zwsp", "off\u200b"), ("on-zwsp", "on\u200b"), ("zwsp-off", "\u200boff"), ("off-soft-hyphen", "of\u00adf")):
            proc, out = self.generate(f"recon-culture-{label}", "-GpuPlaybackRecon", value)
            self.refused(proc, "REFERENCE_FRAME_GPU_PLAYBACK_RECON_INVALID")
            self.assertFalse(out.exists(), f"{value!r}: a refused value left a job behind")

    def test_a_gate_processing_mode_that_equals_an_allowed_one_only_under_a_culture_compare_is_refused(self) -> None:
        # adversary A3 on d9f7baaa (the same class): a committed spec whose playbackProcessing is 'subset'+U+200B passed the culture-aware -cnotin, and
        # the app refuses the forwarded option. The generator's check is ordinal and refuses it, typed, before any job is written.
        clone = self.tmp / "processing-zwsp-repo"
        self.clone_fixture_repo(clone, self.head)
        spec_path = clone / "tools" / "gates" / "output-budget.json"
        spec = json.loads(spec_path.read_text(encoding="utf-8"))
        profile = next(p for p in spec["profiles"] if p["id"] == "wb_locked")
        profile["playbackProcessing"] = profile["playbackProcessing"] + "\u200b"
        spec_path.write_text(json.dumps(spec, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        subprocess.run(["git", "-C", str(clone), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-a", "-m", "spec"], check=True)
        out = self.tmp / "processing-zwsp.job.ps1"
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                     "-SourceCommit", self.head, "-BuildManifestSha256", MANIFEST_SHA, "-ClipId", CLIP_ID, "-RepoRoot", str(clone), "-OutFile", str(out)])
        self.refused(proc, "REFERENCE_FRAME_GATE_PROCESSING_INVALID")
        self.assertFalse(out.exists())

    def test_the_job_acts_on_the_capture_exit_code_and_never_calls_the_candidate_reviewed(self) -> None:
        job = self.emitted()
        self.assertRegex(job, r"\$captureRc\s*=\s*\$LASTEXITCODE[\s\S]*?\$captureRc\s+-ne\s+0")
        # fail closed: a capture command that produced no exit code (a parameter that did not bind) is exit 70, never `exit $null` (= 0)
        self.assertIn("if ($null -eq $LASTEXITCODE) { exit 70 }", job)
        self.assertNotIn("reviewed_instrumented_known_good", job)

    def test_a_failed_capture_exits_outside_every_step_code(self) -> None:
        # REFERENCE-FRAME-JOB-EXIT-CODE-SPACE-1: the capture's code stays the job's exit code (test_playback_receipt_run_binding.py pins that),
        # so the job's OWN step codes moved to 2xx: the capture script's every exit is below 100 (70 from the command wrapper included), and a
        # code outside 1-199 is folded to 199 -- no capture code can read as a step code.
        job = self.emitted()
        steps = {int(code) for code in re.findall(r"Complete-Failed (\d+) '", job)}
        self.assertTrue(steps, "no step codes found: this assertion is stale")
        self.assertTrue(all(200 <= code <= 255 for code in steps), sorted(steps))
        self.assertIn("if ($captureRc -ne 0 -and ($captureRc -lt 1 -or $captureRc -gt 199)) { $captureRc = 199 }", job)
        self.assertEqual(sorted(int(code) for code in re.findall(r"(?m)^\s*exit (\d+)\s*$", job)), [0, 0, 225])
        capture_codes = {int(code) for code in re.findall(r"\bexit (\d+)", _git("show", f"{self.head}:{CLOSURE[0]}").decode("utf-8"))}
        self.assertTrue(capture_codes and max(capture_codes) < 100, sorted(capture_codes))

    def test_the_capture_is_handed_only_the_neutral_view_and_the_originals_are_pinned_first(self) -> None:
        # F-01, statically (the fixture run above proves it in behaviour): the pin precedes the view, the view precedes the one content read,
        # and the -Clip argument is the view of part 0 -- never a decoded part path.
        job = self.emitted()
        order = [job.index(needle) for needle in (
            "Open-AttrCudaReadOnlyHandle -Path $part.path", "New-AttrCudaOwnerFootageView -Directory $OwnerClipDir",
            "Test-AttrCudaFootagePart -Path $view.Path", "$captureCommand = ")]
        self.assertEqual(order, sorted(order))
        self.assertIn("if ($part.index -eq 0) { $clipPath = $view.Path }", job)
        self.assertIn("-Clip '$clipPath'", job)
        self.assertNotIn("$clipPath = @($verifiedParts", job, "the capture is handed a decoded part path again")
        self.assertIn("$OwnerClipDir = New-AttrCudaDirectory -Path (Join-Path $Work 'owner-clip')", job)

    def test_the_generator_never_launches_the_app_or_writes_the_consent_file(self) -> None:
        code = re.sub(r"(?m)^\s*#.*$", "", GENERATOR.read_text(encoding="utf-8"))
        for forbidden in ("Start-Process", "MLVApp.exe", "Set-Content", "Out-File", "venue-clip-consent.json'"):
            self.assertNotIn(forbidden, code, f"the generator must not contain {forbidden!r}")


@requires_pwsh
@requires_windows
class EmittedJobOnAFixtureAgentRootTests(_GeneratorCase):
    """The emitted job RUN on a throwaway agent root (no venue, no app, no capture): the venue-side steps up to the first thing a fixture cannot
    provide. Every failure is typed, names no path, and leaves the capture script unlaunched."""

    def setUp(self) -> None:
        self.agent = self.tmp / ("agent-" + self._testMethodName[-24:])
        (self.agent / "cache").mkdir(parents=True)
        self.short = self.head[:12]

    def stage_build(self, *, manifest_commit: str | None = None) -> str:
        """A cache holding the four files of a staged build, as the assembler and the stage job leave them; returns build.json's sha256."""
        package = io.BytesIO()
        with zipfile.ZipFile(package, "w") as archive:   # the release package: the unrenamed build name inside, a stand-in (never executed)
            # a fixed timestamp, so the same build stages to the same sha256 in every test (the emitted job pins it)
            archive.writestr(zipfile.ZipInfo("MLVApp-release/MLVApp.exe", date_time=(2026, 10, 20, 0, 0, 0)), b"stand-in")
        files = {f"MLVApp-playback-attr-3-cuda-{self.short}-pkg.zip": package.getvalue(), f"MLVApp-playback-attr-3-cuda-{self.short}.exe": b"exe",
                 f"igpu_recon_cuda-playback-attr-3-cuda-{self.short}.dll": b"dll"}
        for name, data in files.items():
            (self.agent / "cache" / name).write_bytes(data)
        sha = {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}
        manifest = {"sourceCommit": manifest_commit or self.head, "dllPairManifestSha256": "cd" * 32, "pendingSymbolPresence": False,
                    "packageZip": {"sha256": sha[f"MLVApp-playback-attr-3-cuda-{self.short}-pkg.zip"]},
                    "exe": {"sha256": sha[f"MLVApp-playback-attr-3-cuda-{self.short}.exe"]},
                    "dll": {"sha256": sha[f"igpu_recon_cuda-playback-attr-3-cuda-{self.short}.dll"]}}
        path = self.agent / "cache" / f"playback-attr-3-cuda-{self.short}-build.json"
        path.write_text(json.dumps(manifest), encoding="utf-8")
        return hashlib.sha256(path.read_bytes()).hexdigest()

    def job_for_this_agent(self, manifest_sha: str, name: str, clip_id: str = CLIP_ID, generator_args: tuple[str, ...] = (),
                           tools_repo: Path | None = None) -> Path:
        """The emitted job for this test's own agent root, written to `<name>.job.ps1`.

        The generator is a pure function of (commit, manifest sha, clip) plus the agent root it bakes into ONE line, `$AgentRoot = '...'`. Every
        test here wants the same job on a different throwaway root, so the generator is launched once per distinct (manifest sha, clip) per class
        -- with an -AgentRoot of its own, so its substitution and allowlist are exercised for real -- and each test re-points that single line at
        its own root. The swap asserts the anchor is unique, so a generator that moved or doubled the line fails loudly here."""
        # tools_repo: a clone whose HEAD is the tooling commit the generator bundles (r19: a capture the generator itself reads, not a bundle swapped after it)
        cache = type(self)._emission_by_inputs
        key = (manifest_sha, clip_id, generator_args, str(tools_repo or ""))
        if key not in cache:
            template_root = self.tmp / f"agent-template-{len(cache)}"
            template_root.mkdir()
            out = self.tmp / f"template-{len(cache)}.job.ps1"
            # r6: an 'on' job may only be generated for the committed venue table's agent root (and a job generated under -OfflineTestMode refuses to run),
            # so an 'on' template takes the table's root by default and the swap below re-points the one line, exactly as it does for an 'off' template.
            root_args = () if ("-GpuPlaybackRecon", "on") == tuple(generator_args[:2]) else ("-AgentRoot", str(template_root))
            gen = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GENERATOR),
                        "-SourceCommit", self.head, "-BuildManifestSha256", manifest_sha, "-ClipId", clip_id, "-RepoRoot", str(tools_repo or self.repo),
                        "-OutFile", str(out), *root_args, *generator_args])
            self.assertEqual(gen.returncode, 0, gen.stdout + gen.stderr)
            cache[key] = out.read_text(encoding="utf-8")
        job, count = re.subn(r"(?m)^\$AgentRoot = '[^']*'$", lambda _m: f"$AgentRoot = '{self.agent}'", cache[key])
        self.assertEqual(count, 1, "the emitted job's $AgentRoot line moved or doubled: this fixture is stale")
        path = self.tmp / f"{name}.job.ps1"
        path.write_text(job, encoding="utf-8")
        return path

    def emit_and_run(self, manifest_sha: str, name: str, clip_id: str = CLIP_ID) -> subprocess.CompletedProcess:
        out = self.job_for_this_agent(manifest_sha, name, clip_id)
        return _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(out)])

    def artifacts(self) -> Path:
        found = list((self.agent / "outbox").glob("reference-frame-*.artifacts"))
        self.assertEqual(len(found), 1, found)
        return found[0]

    def bundle_on_disk(self) -> dict[str, str]:
        work = next((self.agent / "work").glob("reference-frame-*")) / "bundle"
        return {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in work.iterdir()}

    def pinned(self) -> dict[str, str]:
        return {Path(rel).name: hashlib.sha256(_git("show", f"{self.head}:{rel}")).hexdigest() for rel in CLOSURE}

    def test_without_a_staged_build_the_job_writes_the_verified_bundle_then_fails_typed_at_the_build_and_never_runs_the_capture(self) -> None:
        ran = self.emit_and_run(MANIFEST_SHA, "nobuild")
        self.assertNotEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_FAILED STEP=buildVerify", ran.stdout)
        self.assertEqual(self.bundle_on_disk(), self.pinned(), "the bundle on disk is not the pinned bundle")
        result = json.loads((self.artifacts() / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(result["failedStep"], "buildVerify")
        # adversary A2 on d9f7baaa: a failed step's result.json records the recon mode the job was configured with, like the final one does
        self.assertEqual(result.get("captureParameters", {}).get("gpuPlaybackRecon"), "off", result)
        self.assertFalse((self.artifacts() / "capture").exists(), "the capture directory exists: the capture script was launched")

    def test_a_build_json_that_is_not_the_pinned_one_is_refused_before_a_field_of_it_is_read(self) -> None:
        self.stage_build()
        ran = self.emit_and_run(MANIFEST_SHA, "wrongmanifest")
        self.assertIn("RESULT=REFERENCE_FRAME_FAILED STEP=buildVerify", ran.stdout)
        self.assertIn("ATTRCUDA_BUILD_MANIFEST_SHA_MISMATCH", ran.stdout)

    def test_a_staged_build_of_another_commit_is_refused(self) -> None:
        sha = self.stage_build(manifest_commit="0" * 40)
        ran = self.emit_and_run(sha, "othercommit")
        self.assertIn("ATTRCUDA_BUILD_MANIFEST_COMMIT_MISMATCH", ran.stdout)

    # --- the clip part check, against SYNTHETIC footage (the job's baked parts are swapped for a throwaway file; owner footage is never read) ---
    def run_with_synthetic_part(self, name: str, *, data: bytes | None, declared_length: int, declared_sha: str,
                                edit: tuple[str, str] | None = None) -> tuple[subprocess.CompletedProcess, Path]:
        sha = self.stage_build()
        gen_out = self.job_for_this_agent(sha, name)
        # the base extension a real part 0 carries (the job views part i under the neutral name for index i, which checks it)
        part = self.tmp / (f"{name}-synthetic-part" + MLV_EXTENSION)
        if data is not None:
            part.write_bytes(data)
        encoded = base64.b64encode(str(part).replace("\\", "/").encode("utf-8")).decode("ascii")
        parts = json.dumps([{"index": 0, "pathBase64": encoded, "length": declared_length, "sha256": declared_sha}], separators=(",", ":"))
        job = gen_out.read_text(encoding="utf-8")
        swapped, count = re.subn(r"(?m)^\$OwnerPartsJson = '.*'$", lambda _m: f"$OwnerPartsJson = '{parts}'", job)
        self.assertEqual(count, 1)
        if edit is not None:   # a fault injected into the job's own text, at an anchor that must stay unique
            self.assertEqual(swapped.count(edit[0]), 1, f"injection anchor {edit[0]!r} is not unique: this fixture is stale")
            swapped = swapped.replace(edit[0], edit[1])
        gen_out.write_text(swapped, encoding="utf-8")
        return _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(gen_out)]), part

    def test_a_clip_part_that_is_absent_fails_typed_without_naming_a_path(self) -> None:
        ran, part = self.run_with_synthetic_part("absent", data=None, declared_length=10, declared_sha="00" * 32)
        self.assertNotEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_FAILED STEP=footageVerify", ran.stdout)
        self.assertIn("FOOTAGE_PART_NOT_FOUND part=0", ran.stdout)
        self.assertNotIn(part.name, ran.stdout + ran.stderr, "a footage path reached the output")
        self.assertFalse((self.artifacts() / "capture").exists())

    def test_a_clip_part_with_the_wrong_content_is_refused_by_hash_and_by_length(self) -> None:
        data = b"synthetic-footage-0123456789"
        ran, _ = self.run_with_synthetic_part("badsha", data=data, declared_length=len(data), declared_sha="00" * 32)
        self.assertIn("FOOTAGE_PART_SHA256_MISMATCH part=0", ran.stdout)
        ran, _ = self.run_with_synthetic_part("badlen", data=data, declared_length=len(data) + 1, declared_sha=hashlib.sha256(data).hexdigest())
        self.assertIn("FOOTAGE_PART_LENGTH_MISMATCH part=0", ran.stdout)

    def test_a_capture_the_script_refuses_is_a_failed_capture_carrying_the_scripts_own_exit_code(self) -> None:
        # The synthetic part is not footage, so capture-reference-frame.ps1 itself refuses before it would launch anything (its clip-length gate,
        # exit 42 CLIP_LENGTH_UNKNOWN). The job ran the capture script out of the verified bundle, under the gate profile, and never reinterprets
        # its exit code: it is the job's exit code (and captureExitCode, CAPTURE_EXIT=), no step code shares it (the job's own are 2xx,
        # REFERENCE-FRAME-JOB-EXIT-CODE-SPACE-1), and the result's status is capture-failed, never a candidate.
        data = b"synthetic-footage-0123456789"
        ran, _ = self.run_with_synthetic_part("goodpart", data=data, declared_length=len(data), declared_sha=hashlib.sha256(data).hexdigest())
        captured = self.artifacts() / "capture-stdout.txt"
        self.assertEqual(ran.returncode, 42, ran.stdout + ran.stderr + (captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"))
        self.assertIn("RESULT=REFERENCE_FRAME_CAPTURE_FAILED EXIT=42 CAPTURE_EXIT=42", ran.stdout)
        self.assertNotIn("CAPTURE_OK", ran.stdout)
        result = json.loads((self.artifacts() / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(result["status"], "capture-failed")
        self.assertEqual(result["exitCode"], 42)
        self.assertEqual(result["captureExitCode"], 42)
        self.assertEqual(result["gateProfile"]["startFrame"], 120)
        self.assertIsNone(result["candidateSha256"])
        self.assertIn("CAPTURE: REFUSED", (self.artifacts() / "capture-stdout.txt").read_text(encoding="utf-8-sig"))
        self.assertFalse((self.artifacts() / "capture" / "reference-frame-candidate.json").exists())

    # --- F-01 footage-path-disclosure: a SUCCESSFUL capture publishes nothing that names the owner's part path ---------------------------------
    APP_LOG_PREFIX = "[2026-11-20T00:00:00.000Z] [info] [0x1] "

    def run_stand_in_capture(self, name: str, edit: tuple[str, str] | None = None,
                             more_edits: tuple[tuple[str, str], ...] = (), generator_args: tuple[str, ...] = (),
                             env_probe: Path | None = None, app_log_extra: str = "",
                             inherited_env: dict[str, str] | None = None,
                             tools_repo: Path | None = None) -> tuple[subprocess.CompletedProcess, Path, Path, str, Path, str]:
        """The emitted job run end to end against a stand-in app; returns (ran, outbox, part, part sha256, the app's argv file, the path marker).
        inherited_env is added to the environment the JOB is launched with (the venue agent's ambient environment)."""
        marker = "OWNERREALPATHMARKERq7z3"
        owner_dir = self.tmp / f"{marker}-dir"
        owner_dir.mkdir(exist_ok=True)
        part = write_synthetic_mlv(owner_dir / (f"{marker}-part" + MLV_EXTENSION), oracle_tests.FORTY_SECONDS_AT_23976)
        part_bytes = part.read_bytes()
        part_sha = hashlib.sha256(part_bytes).hexdigest()
        sha = self.stage_build()
        gen_out = self.job_for_this_agent(sha, name, generator_args=generator_args, tools_repo=tools_repo)
        app_dir = self.tmp / "stand-in-app"
        app_dir.mkdir(exist_ok=True)
        log_template = app_dir / "app.log.template"
        # the app's own record prefix ([utc] [LEVEL] [0x<thread>] ), which the recon evidence gate anchors on
        log_template.write_text(self.APP_LOG_PREFIX + "playback_smoke.start session=1\n" + self.APP_LOG_PREFIX + oracle_tests._good_line() + "\n" + app_log_extra, encoding="utf-8")
        grab = app_dir / "grab.template"
        grab.write_bytes(b"\0" * 65536)
        args_file = app_dir / "app-args.json"
        fake = oracle_tests._make_fake_app(app_dir, exit_code=0, args_file=args_file, copies=(
            (log_template, oracle_tests.LOG_DESTINATION), (grab, "%MLVAPP_CRASH_FORENSICS_LOG_DIR%\\reference-frame.png")))
        encoded = base64.b64encode(str(part).replace("\\", "/").encode("utf-8")).decode("ascii")
        parts = json.dumps([{"index": 0, "pathBase64": encoded, "length": len(part_bytes), "sha256": part_sha}], separators=(",", ":"))
        job = gen_out.read_text(encoding="utf-8")
        job, count = re.subn(r"(?m)^\$OwnerPartsJson = '.*'$", lambda _m: f"$OwnerPartsJson = '{parts}'", job)
        self.assertEqual(count, 1)
        if env_probe is not None:
            # a wrapper in front of the stand-in that records the MLVAPP_GPU_PLAYBACK_RECON* and MLVAPP_GPU_EXPORT* environment the app would have been launched with
            probe = app_dir / "env-probe.cmd"
            # r4 (adversary A1 on ecf8ffd5): and every other MLVAPP_* variable, so a test can see what else of the venue's environment reached the app
            probe.write_text(f'@echo off\r\nset MLVAPP_GPU_PLAYBACK_RECON> "{env_probe}" 2>nul\r\nset MLVAPP_GPU_EXPORT>> "{env_probe}" 2>nul\r\n'
                             f'set MLVAPP_>> "{env_probe}" 2>nul\r\ncall "{fake}" %*\r\nexit /b %errorlevel%\r\n', encoding="ascii")
            fake = probe
        self.assertEqual(job.count("-Exe '$exePath'"), 1, "the capture's -Exe anchor moved: this fixture is stale")
        job = job.replace("-Exe '$exePath'", f"-Exe '{fake}'")
        for anchor, injected in (() if edit is None else (edit,)) + tuple(more_edits):
            self.assertEqual(job.count(anchor), 1, f"injection anchor {anchor!r} is not unique: this fixture is stale")
            job = job.replace(anchor, injected)
        gen_out.write_text(job, encoding="utf-8")
        job_env = None if inherited_env is None else {**os.environ, **inherited_env}
        ran = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(gen_out)], env=job_env)
        return ran, self.artifacts(), part, part_sha, args_file, marker

    def test_a_successful_capture_publishes_no_artifact_naming_the_part_path_and_the_capture_sees_only_the_neutral_view(self) -> None:
        # The real capture script runs out of the verified bundle against a stand-in app (oracle_tests' fake: records its argv, writes a
        # receipt carrying this run's nonce and a stand-in grab). The only edit to the emitted job is the two things a fixture cannot provide:
        # the part (a synthetic 41 s clip in a directory, and under a name, that carry a distinctive marker) and the -Exe the capture launches
        # (the stand-in, since the staged exe in a fixture cache is not a program). Everything between -- the part check, the view, the pin,
        # the capture command, the publish -- is the job's own code.
        ran, pub, part, part_sha, args_file, marker = self.run_stand_in_capture("success")
        captured = pub / "capture-stdout.txt"
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr + (captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"))
        self.assertIn("RESULT=REFERENCE_FRAME_CAPTURE_OK", ran.stdout)
        self.assertTrue((pub / "capture" / "reference-frame-candidate.json").is_file())

        # 1. no published file -- the capture's stdout, result.json, the candidate manifest, the app's log, anything -- names the part
        needles = {marker, part.name, str(part), str(part).replace("\\", "/"), str(part).replace("\\", "\\\\")}
        leaks = []
        for published in sorted(p for p in pub.rglob("*") if p.is_file()):
            data = published.read_bytes()
            for needle in needles:
                if needle.encode("utf-8") in data or needle.encode("utf-16-le") in data:
                    leaks.append(f"{published.relative_to(pub)} names {needle!r}")
        self.assertEqual(leaks, [], "a published artifact names the owner's footage path (F-01)")
        for stream in (ran.stdout, ran.stderr):
            self.assertNotIn(marker, stream, "the job's own output names the owner's footage path")

        # 2. the capture -- and so the app -- received only the neutral view under the job's work directory
        argv = json.loads(args_file.read_text(encoding="utf-8"))
        given = Path(argv[argv.index("--input") + 1])
        work = next((self.agent / "work").glob("reference-frame-*"))
        self.assertEqual(given.name.lower(), ("owner-clip" + MLV_EXTENSION).lower(), argv)
        self.assertEqual(given.parent, work / "owner-clip", argv)
        self.assertNotIn(marker, json.dumps(argv))
        manifest = json.loads((pub / "capture" / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(manifest["clip"]["sha256"].lower(), part_sha, "the view the capture hashed is not the verified part")
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["status"], result["exitCode"], result["captureExitCode"]), ("candidate-unreviewed", 0, 0))
        self.assertIn(result["footageView"]["mode"], ("symlink", "copy"))
        self.assertIs(result["footageView"]["intactAfterCapture"], True)

        # 3. the original is untouched, and the job removed its view entry when it closed the workspace
        self.assertEqual(hashlib.sha256(part.read_bytes()).hexdigest(), part_sha)
        self.assertEqual([p.name for p in (work / "owner-clip").iterdir()], [], "a view entry outlived the job")

    # --- REFERENCE-FRAME-GPU-PLAYBACK-RECON-ARG-1: the recon setting, run end to end against the stand-in app --------------------------------------
    def probed_env(self, probe: Path) -> dict[str, str]:
        pairs = (line.split("=", 1) for line in probe.read_text(encoding="utf-8", errors="replace").splitlines() if "=" in line)
        return {key: value for key, value in pairs}

    @staticmethod
    def gpu_summary_line(session: object = 0, cpu: object = 0, recon: object = 480, texture_readback: object = 0, texture_no_readback: object = 0,
                         suffix: str = "") -> str:
        """The app's playback_smoke.gpu_summary record (MainWindow.cpp prints exactly these fields), after the stand-in's summary line (session=0).
        suffix is whatever the log's message pattern appends after the six fields (for example a source location)."""
        return (f"{EmittedJobOnAFixtureAgentRootTests.APP_LOG_PREFIX}playback_smoke.gpu_summary session={session} cpu_frames={cpu} gpu_preview_frames=0 gpu_recon_readback_frames={recon} "
                f"gpu_texture_readback_frames={texture_readback} gpu_texture_no_readback_frames={texture_no_readback}{suffix}\n")

    def test_a_recon_on_job_launches_the_app_with_the_recon_env_and_records_it_in_result_json(self) -> None:
        probe = self.tmp / "recon-on-env.txt"
        ran, pub, _part, _sha, _args, _marker = self.run_stand_in_capture("reconon", generator_args=("-GpuPlaybackRecon", "on"), env_probe=probe,
                                                                        app_log_extra=self.gpu_summary_line())
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        env = self.probed_env(probe)
        self.assertEqual(env.get("MLVAPP_GPU_PLAYBACK_RECON"), "1", env)
        self.assertEqual(env.get("MLVAPP_GPU_PLAYBACK_RECON_BACKEND"), "cuda", env)
        work = next((self.agent / "work").glob("reference-frame-*"))
        dll = env.get("MLVAPP_GPU_PLAYBACK_RECON_DLL", "")
        self.assertEqual(Path(dll).name, "igpu_recon_cuda.dll", env)
        self.assertTrue(Path(dll).is_file(), f"the DLL the app is told to load does not exist: {dll}")
        self.assertIn(str(work), dll, "the DLL is not the one the job deployed under its own work directory")
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(result["captureParameters"]["gpuPlaybackRecon"], "on")
        self.assertEqual((result["status"], result["exitCode"]), ("candidate-unreviewed", 0))
        self.assertIs(result["gpuReconEvidence"]["ok"], True, result["gpuReconEvidence"])
        self.assertEqual((result["gpuReconEvidence"]["cpuFrames"], result["gpuReconEvidence"]["reconFrames"]), (0, 480))
        manifest = json.loads((pub / "capture" / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        applied = manifest["settings"]["envApplied"]
        self.assertIn("MLVAPP_GPU_PLAYBACK_RECON", applied)
        self.assertIn("MLVAPP_PLAYBACK_QUALITY_MODE", applied, "the profile's quality mode was lost when the recon env joined it")

    def held_capture_dir(self) -> Path:
        """Where an 'on' job holds a capture it did not release: <agent>\\work\\<job>\\capture-staging."""
        return next((self.agent / "work").glob("reference-frame-*")) / "capture-staging"

    # --- adversary A1 on 4cb84958: 'on' REQUESTS the GPU recon, so the job accepts the capture only when the app's own counters show it ran ----------
    def assert_recon_not_proven(self, name: str, log_extra: str, reason_token: str) -> None:
        ran, pub, _part, _sha, _args, _marker = self.run_stand_in_capture(name, generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=log_extra)
        self.assertEqual(ran.returncode, 228, ran.stdout + ran.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_CAPTURE_FAILED EXIT=228 CAPTURE_EXIT=0", ran.stdout)
        self.assertNotIn("CAPTURE_OK", ran.stdout)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["status"], result["exitCode"], result["captureExitCode"]), ("capture-failed", 228, 0))
        self.assertIsNone(result["candidateSha256"], "a capture whose GPU recon was not proven was named a candidate")
        self.assertEqual(result["steps"]["reconEvidence"], 228)
        self.assertIs(result["gpuReconEvidence"]["ok"], False)
        self.assertIn(reason_token, result["gpuReconEvidence"]["reason"])
        # the manifest the capture wrote still calls itself a candidate, so it is voided: the marker a reader honours, and the stamp in place.
        # r7: and the capture is HELD in staging, never released into the outbox, whatever landed (the voiding layers are best effort)
        held = self.held_capture_dir()
        self.assertFalse((pub / "capture").exists(), "an unproven capture was released into the outbox")
        self.assertIs(result["captureStaging"]["held"], True)
        self.assertTrue((held / "reference-frame-candidate.invalid").is_file())
        manifest = json.loads((held / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((manifest["status"], manifest["invalid"]), ("invalid", True))
        # adversary pass 4 A1: result.json says what the voiding did, the way the 225 path says it (marker landed, stamp landed, nothing quarantined)
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"], result["candidateQuarantined"]), (True, True, None))

    def test_a_recon_on_capture_that_ran_any_frame_on_the_cpu_is_not_a_candidate(self) -> None:
        # the adversary's input: MLVAPP_GPU_FAULT_INJECT in the venue's environment suppresses CUDA and the rest of the capture plays on the CPU
        self.assert_recon_not_proven("recon-cpu-frames", self.gpu_summary_line(cpu=3, recon=477), "CPU_FRAMES_NONZERO")

    def test_a_recon_on_capture_with_no_gpu_summary_is_not_a_candidate(self) -> None:
        self.assert_recon_not_proven("recon-no-gpu-line", "", "GPU_SUMMARY_ABSENT")

    def test_a_recon_on_capture_whose_gpu_summary_belongs_to_another_session_is_not_a_candidate(self) -> None:
        self.assert_recon_not_proven("recon-other-session", self.gpu_summary_line(session=7), "GPU_SUMMARY_ABSENT")

    def test_a_recon_on_capture_with_no_gpu_frames_at_all_is_not_a_candidate(self) -> None:
        self.assert_recon_not_proven("recon-zero-gpu", self.gpu_summary_line(recon=0), "NO_GPU_RECON_FRAMES")

    def test_a_recon_on_capture_whose_counter_is_not_a_decimal_count_is_not_a_candidate(self) -> None:
        for label, bad in (("hex", "0x0"), ("empty", ""), ("null", "null")):
            with self.subTest(label):
                self.assert_recon_not_proven(f"recon-bad-{label}", self.gpu_summary_line(cpu=bad), "COUNTER_NOT_NUMERIC")

    # --- adversary A1 on bdf4b3a5 (pass 2, introduced major): a trailing source-location suffix must never overwrite the app's own counters ----------
    FAKE_LOCATION_SUFFIX = " (C:/build cpu_frames=0 gpu_recon_readback_frames=480 x/platform/qt/MainWindow.cpp:31715)"

    def test_a_recon_on_capture_whose_log_line_carries_counter_lookalikes_after_the_real_fields_is_not_a_candidate(self) -> None:
        # the adversary's input: the real counters say 480 CPU frames and no GPU frame; a location suffix then spells 'cpu_frames=0 ... =480'
        self.assert_recon_not_proven("recon-suffix-overwrite", self.gpu_summary_line(cpu=480, recon=0, suffix=self.FAKE_LOCATION_SUFFIX), "CPU_FRAMES_NONZERO")

    def test_a_recon_on_capture_whose_counter_run_repeats_a_counter_is_not_a_candidate(self) -> None:
        # the same class without a separating token: a repeated key inside the contiguous key=value run is ambiguous, so it is unproven (never last-wins)
        self.assert_recon_not_proven("recon-duplicate-counter", self.gpu_summary_line(cpu=480, recon=0, suffix=" cpu_frames=0 gpu_recon_readback_frames=480"),
                                     "COUNTER_DUPLICATE")

    # --- adversary A1 on 973b6efa (pass 3, introduced major): a record is read only where it STARTS the record body, never as text inside another record ---
    FORGED_GPU_SUMMARY = ("playback_smoke.gpu_summary session=0 cpu_frames=0 gpu_preview_frames=0 gpu_recon_readback_frames=480 "
                          "gpu_texture_readback_frames=0 gpu_texture_no_readback_frames=0 x")

    def test_a_recon_on_capture_whose_later_record_carries_a_forged_gpu_summary_in_its_location_is_not_a_candidate(self) -> None:
        # the adversary's input: the real record says 480 CPU frames; a LATER record (overlap_summary) carries a build path that spells a whole gpu_summary
        later = f"{self.APP_LOG_PREFIX}playback_smoke.overlap_summary session=0 frames=480 (C:/b {self.FORGED_GPU_SUMMARY}/platform/qt/MainWindow.cpp:1)\n"
        self.assert_recon_not_proven("recon-forged-later-record", self.gpu_summary_line(cpu=480, recon=0) + later, "CPU_FRAMES_NONZERO")

    # --- adversary A1 on c30fba42 (pass 4, introduced major): the 228 voiding path publishes the same three fields the 225 path does -----------------
    # The injections below are the 225 tests' (VIEW_CHANGED family), re-anchored on the recon block's own lines.
    RECON_MANIFEST_ANCHOR = "$reconManifestPath = Join-Path $captureOut 'reference-frame-candidate.json'"
    RECON_STAMP_PUBLISH_FAILS = ("[void](Publish-AttrCudaText -Path $reconManifestPath -Value ($reconDoc | ConvertTo-Json -Depth 64))",
                                 "throw 'INJECTED_CANDIDATE_PUBLISH_FAILURE'")
    RECON_MARKER_PUBLISH_FAILS = ("[void](Publish-AttrCudaText -Path (Join-Path $captureOut 'reference-frame-candidate.invalid') ",
                                  "throw 'INJECTED_MARKER_PUBLISH_FAILURE'; [void](Publish-AttrCudaText -Path (Join-Path $captureOut 'reference-frame-candidate.invalid') ")
    RECON_MOVE_FAILS = ("Move-Item -LiteralPath $reconManifestPath -Destination ",
                        "throw 'INJECTED_QUARANTINE_RENAME_FAILURE'; Move-Item -LiteralPath $reconManifestPath -Destination ")
    RECON_STAMP_UNPARSEABLE = (RECON_MANIFEST_ANCHOR, RECON_MANIFEST_ANCHOR + "; [IO.File]::WriteAllText($reconManifestPath, '{\"status\": \"candidate-unreviewed\", \"truncated')")
    RECON_MANIFEST_ABSENT = (RECON_MANIFEST_ANCHOR, RECON_MANIFEST_ANCHOR + "; Remove-Item -LiteralPath $reconManifestPath -Force")

    def run_recon_voided(self, name: str, *edits: tuple[str, str]) -> tuple[subprocess.CompletedProcess, Path]:
        """An 'on' capture whose app log shows CPU frames (so the job exits 228), with injected failures in the voiding layers."""
        ran, pub, *_ = self.run_stand_in_capture(name, generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(cpu=480, recon=0),
                                                 edit=edits[0] if edits else None, more_edits=tuple(edits[1:]))
        self.assertEqual(ran.returncode, 228, ran.stdout + ran.stderr)
        return ran, pub

    def assert_voided_publishes(self, pub: Path, expected: tuple, *, candidate_indexed: bool = False) -> dict:
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["status"], result["exitCode"], result["captureExitCode"]), ("capture-failed", 228, 0))
        self.assertIsNone(result["candidateSha256"])
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"], result["candidateQuarantined"]), expected)
        self.assertEqual(self._frame_provenance().index_capture_records(str(pub)), {}, "frame_provenance still indexes the voided capture")
        # r7: a voided capture is held in staging whatever mix of marker and stamp landed, never released into the outbox
        self.assertFalse((pub / "capture").exists(), "a voided capture was released into the outbox")
        self.assertIs(result["captureStaging"]["held"], True)
        self.assertTrue((self.held_capture_dir() / "reference-frame.png").is_file(), "the held capture is not in staging")
        return result

    def test_a_voided_recon_capture_whose_marker_and_stamp_both_land_publishes_both_as_true(self) -> None:
        ran, pub = self.run_recon_voided("recon-void-both")
        self.assert_voided_publishes(pub, (True, True, None))

    def test_a_voided_recon_capture_whose_stamp_fails_publishes_the_stamp_as_false_and_the_marker_as_true(self) -> None:
        ran, pub = self.run_recon_voided("recon-void-stampfails", self.RECON_STAMP_PUBLISH_FAILS)
        self.assertIn("CANDIDATE_NOT_INVALIDATED", ran.stdout)
        self.assert_voided_publishes(pub, (False, True, None))
        manifest = json.loads((self.held_capture_dir() / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(manifest["status"], "candidate-unreviewed", "the marker alone is all the stamp-less manifest carries: the capture is held, so no reader meets it")

    def test_a_voided_recon_capture_whose_manifest_does_not_parse_publishes_the_stamp_as_false(self) -> None:
        ran, pub = self.run_recon_voided("recon-void-unparseable", self.RECON_STAMP_UNPARSEABLE)
        self.assertIn("CANDIDATE_NOT_INVALIDATED", ran.stdout)
        self.assert_voided_publishes(pub, (False, True, None))

    def test_a_voided_recon_capture_whose_marker_fails_publishes_the_marker_as_false_and_the_stamp_as_true(self) -> None:
        ran, pub = self.run_recon_voided("recon-void-markerfails", self.RECON_MARKER_PUBLISH_FAILS)
        self.assertIn("CANDIDATE_MARKER_NOT_WRITTEN", ran.stdout)
        self.assert_voided_publishes(pub, (True, False, None))
        self.assertFalse((self.held_capture_dir() / "reference-frame-candidate.invalid").exists())

    def test_a_voided_recon_capture_whose_marker_and_stamp_both_fail_is_quarantined_and_publishes_it(self) -> None:
        ran, pub = self.run_recon_voided("recon-void-quarantine", self.RECON_STAMP_PUBLISH_FAILS, self.RECON_MARKER_PUBLISH_FAILS)
        self.assert_voided_publishes(pub, (False, False, True))
        capture = self.held_capture_dir()
        self.assertFalse((capture / "reference-frame-candidate.json").exists(), "the manifest still carries the candidate name")
        self.assertIn("candidate-unreviewed", (capture / "reference-frame-candidate.INVALID.json").read_text(encoding="utf-8-sig"))

    def test_a_voided_recon_capture_whose_quarantine_move_throws_publishes_the_quarantine_as_false(self) -> None:
        ran, pub = self.run_recon_voided("recon-void-movefails", self.RECON_STAMP_PUBLISH_FAILS, self.RECON_MARKER_PUBLISH_FAILS, self.RECON_MOVE_FAILS)
        self.assertIn("CANDIDATE_NOT_QUARANTINED", ran.stdout)
        self.assertIn("INJECTED_QUARANTINE_RENAME_FAILURE", ran.stdout)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"], result["candidateQuarantined"]), (False, False, False))
        # r4 (B1): the failed move leaves the manifest as the capture wrote it, so the capture is HELD in staging, never published as a candidate
        held = next((self.agent / "work").glob("reference-frame-*")) / "capture-staging"
        self.assertTrue((held / "reference-frame-candidate.json").is_file(), "the failed move must leave the manifest as the capture wrote it")
        self.assertEqual(sorted(p.name for p in held.glob("*INVALID*")), [])
        self.assertFalse((pub / "capture").exists())
        self.assert_no_candidate_anywhere_in_the_outbox()

    def test_a_voided_recon_capture_numbers_an_occupied_quarantine_target_the_way_the_225_path_does(self) -> None:
        # the sweep's row 7: the 225 path numbers .INVALID.json, .INVALID.1.json ...; a fixed name makes the move throw and leaves the candidate name in place
        plant = (self.RECON_MANIFEST_ANCHOR, self.RECON_MANIFEST_ANCHOR + "; [IO.File]::WriteAllText((Join-Path $captureOut 'reference-frame-candidate.INVALID.json'), 'earlier-run')")
        ran, pub = self.run_recon_voided("recon-void-occupied", plant, self.RECON_STAMP_PUBLISH_FAILS, self.RECON_MARKER_PUBLISH_FAILS)
        self.assertNotIn("CANDIDATE_NOT_QUARANTINED", ran.stdout, "the quarantine rename threw on an occupied target")
        self.assert_voided_publishes(pub, (False, False, True))
        capture = self.held_capture_dir()
        self.assertEqual((capture / "reference-frame-candidate.INVALID.json").read_text(encoding="utf-8-sig"), "earlier-run", "an earlier quarantine was overwritten")
        self.assertIn("candidate-unreviewed", (capture / "reference-frame-candidate.INVALID.1.json").read_text(encoding="utf-8-sig"))

    def test_a_voided_recon_capture_with_no_manifest_publishes_only_the_marker(self) -> None:
        # nothing to stamp or quarantine (null, as in the 225 path), but the marker is still written by this path, so it is reported as landed
        ran, pub = self.run_recon_voided("recon-void-nomanifest", self.RECON_MANIFEST_ABSENT)
        self.assert_voided_publishes(pub, (None, True, None))

    def test_a_voided_recon_capture_whose_view_also_changed_records_both_causes(self) -> None:
        # the sweep's row 1: 228 wins the exit code, but the steps and the invalid reasons keep the view change, as the 225 path would have recorded it
        ran, pub = self.run_recon_voided("recon-void-viewchanged", self.VIEW_CHANGED)
        result = self.assert_voided_publishes(pub, (True, True, None))
        self.assertEqual((result["steps"]["reconEvidence"], result["steps"]["footageViewIntact"]), (228, 225))
        self.assertIs(result["footageView"]["intactAfterCapture"], False)
        marker = json.loads((self.held_capture_dir() / "reference-frame-candidate.invalid").read_text(encoding="utf-8-sig"))
        self.assertIn("OWNER_FOOTAGE_VIEW_CHANGED_DURING_CAPTURE", marker["invalid_reasons"])
        self.assertTrue(any(reason.startswith("GPU_RECON_NOT_PROVEN") for reason in marker["invalid_reasons"]), marker)

    # --- key blocker B1 on 3a28fbf2 (sol, fable key3): an unproven 'on' capture is never indexable, even when every voiding layer AND the result fail --
    # The voiding layers (marker, stamp, quarantine) and result.json are all best effort, and frame_provenance reads an absent / torn / status-less
    # parent result as "not failed", so no sequence of best-effort writes can make 'unproven' hold. The 'on' job therefore captures into a staging
    # directory under its own work tree, outside every outbox, and releases it into <outbox>\<job>.artifacts\capture only when it may be indexed
    # (proven and intact) or is voided (a layer landed, or no candidate manifest is left). Anything else stays in staging.
    RESULT_PUBLISH_FAILS = ("try { [void](Publish-AttrCudaText -Path (Join-Path $Pub 'result.json')",
                            "try { throw 'INJECTED_RESULT_PUBLISH_FAILURE'; [void](Publish-AttrCudaText -Path (Join-Path $Pub 'result.json')")
    # Complete-Failed's fallback result.json is skipped too (its guard reads $PubReady): the parent result is then absent
    FALLBACK_RESULT_NOT_WRITTEN = ("function Complete-Failed([int]$Code, [string]$Step, [string]$Message) {",
                                   "function Complete-Failed([int]$Code, [string]$Step, [string]$Message) {\r\n    $PubReady = $false")
    # a torn result.json: the publish wrote half a document and threw
    RESULT_TORN = ("try { [void](Publish-AttrCudaText -Path (Join-Path $Pub 'result.json')",
                   "try { [IO.File]::WriteAllText((Join-Path $Pub 'result.json'), '{\"status\": \"capture-fai'); throw 'INJECTED_TORN_RESULT'; [void](Publish-AttrCudaText -Path (Join-Path $Pub 'result.json')")

    def assert_no_candidate_anywhere_in_the_outbox(self) -> None:
        indexed = self._frame_provenance().index_capture_records(str(self.agent / "outbox"))
        self.assertEqual(indexed, {}, "frame_provenance indexes a capture whose GPU recon was not proven")

    def run_recon_every_layer_fails(self, name: str, *more: tuple[str, str]) -> tuple[subprocess.CompletedProcess, Path]:
        """An 'on' capture with CPU frames (unproven) where the marker, the stamp and the quarantine move all fail, plus whatever else `more` breaks."""
        ran, pub, *_ = self.run_stand_in_capture(name, generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(cpu=480, recon=0),
                                                 edit=self.RECON_STAMP_PUBLISH_FAILS, more_edits=(self.RECON_MARKER_PUBLISH_FAILS, self.RECON_MOVE_FAILS) + more)
        return ran, pub

    def test_an_unproven_recon_capture_is_not_indexable_when_every_voiding_layer_fails_and_the_parent_result_is_absent(self) -> None:
        ran, pub = self.run_recon_every_layer_fails("recon-b1-absent", self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_PUBLISH_FAILS)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        self.assertFalse((pub / "result.json").exists(), "fixture is stale: the parent result was meant to be absent")
        self.assert_no_candidate_anywhere_in_the_outbox()

    def test_an_unproven_recon_capture_is_not_indexable_when_every_voiding_layer_fails_and_the_parent_result_is_torn(self) -> None:
        ran, pub = self.run_recon_every_layer_fails("recon-b1-torn", self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_TORN)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        with self.assertRaises(ValueError):
            json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assert_no_candidate_anywhere_in_the_outbox()

    def test_an_unproven_recon_capture_is_not_indexable_when_every_voiding_layer_fails_and_the_parent_result_is_the_status_less_fallback(self) -> None:
        ran, pub = self.run_recon_every_layer_fails("recon-b1-fallback", self.RESULT_PUBLISH_FAILS)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        fallback = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((fallback["failedStep"], fallback.get("status")), ("publishResult", None), "fixture is stale: expected the status-less fallback")
        self.assert_no_candidate_anywhere_in_the_outbox()

    def test_a_recon_capture_the_job_dies_on_before_it_can_void_it_is_not_indexable(self) -> None:
        # fable's second input: the capture script wrote the manifest as a candidate, and the job process is gone before the marker is written
        die = (self.RECON_MANIFEST_ANCHOR, self.RECON_MANIFEST_ANCHOR + "; exit 91")
        ran, *_ = self.run_stand_in_capture("recon-b1-killed", generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(cpu=480, recon=0), edit=die)
        self.assertEqual(ran.returncode, 91, ran.stdout + ran.stderr)
        self.assert_no_candidate_anywhere_in_the_outbox()

    def test_a_recon_capture_with_the_footage_view_changed_and_every_voiding_layer_failing_is_not_indexable_even_with_the_result_gone(self) -> None:
        # the 225 sibling: counters are fine, so the capture is GPU-proven, but a view changed; the same fail-closed placement applies
        ran, pub, *_ = self.run_stand_in_capture("recon-b1-225", generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(),
                                                 edit=self.VIEW_CHANGED,
                                                 more_edits=(self.STAMP_PUBLISH_FAILS, self.MARKER_PUBLISH_FAILS,
                                                             ("Move-Item -LiteralPath $candidatePath -Destination ", "throw 'INJECTED_QUARANTINE_RENAME_FAILURE'; Move-Item -LiteralPath $candidatePath -Destination "),
                                                             self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_PUBLISH_FAILS))
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        self.assert_no_candidate_anywhere_in_the_outbox()

    # --- adversary A1 on ac80ede1 (introduced major): the stamp assumes the manifest is a JSON object -------------------------------------------------
    # A manifest whose root is an ARRAY parses, takes the stamp on every element and serializes back as an array, so the stamp "lands" ($true) but
    # frame_provenance does not read an array root as stamped, and the voided capture is released and indexed. The stamp therefore requires an object
    # root; any other root counts as "stamp failed", which sends the job on to the sibling marker and then the quarantine rename.
    ARRAY_ROOT = "'[{\"status\":\"candidate-unreviewed\"},{\"status\":\"candidate-unreviewed\"}]'"
    RECON_MANIFEST_ARRAY_ROOT = (RECON_MANIFEST_ANCHOR, RECON_MANIFEST_ANCHOR + "; [IO.File]::WriteAllText($reconManifestPath, " + ARRAY_ROOT + ")")
    CANDIDATE_MANIFEST_ARRAY_ROOT = ("$candidatePath = Join-Path $captureOut 'reference-frame-candidate.json'",
                                     "$candidatePath = Join-Path $captureOut 'reference-frame-candidate.json'; [IO.File]::WriteAllText($candidatePath, " + ARRAY_ROOT + ")")

    def test_the_result_gone_and_the_marker_failing_an_unproven_recon_capture_with_an_array_root_manifest_is_not_indexable(self) -> None:
        ran, pub, *_ = self.run_stand_in_capture("recon-a1-array228", generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(cpu=480, recon=0),
                                                 edit=self.RECON_MANIFEST_ARRAY_ROOT,
                                                 more_edits=(self.RECON_MARKER_PUBLISH_FAILS, self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_PUBLISH_FAILS))
        self.assertIn("CANDIDATE_NOT_INVALIDATED", ran.stdout, "the stamp claimed to land on a manifest whose root is not an object")
        self.assert_no_candidate_anywhere_in_the_outbox()

    def test_the_225_sibling_a_view_changed_capture_with_an_array_root_manifest_and_no_marker_or_result_is_not_indexable(self) -> None:
        # the 225 sibling on an 'on' job (the recon is proven, so only the view change voids it). An 'off' job's 225 path is the base's, byte for byte, and is not
        # changed by this card (test_the_default_job_keeps_the_exact_text_around_every_recon_seam pins its text).
        ran, *_ = self.run_stand_in_capture("a1-array225", generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(), edit=self.VIEW_CHANGED,
                                            more_edits=(self.CANDIDATE_MANIFEST_ARRAY_ROOT, self.MARKER_PUBLISH_FAILS, self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_PUBLISH_FAILS))
        self.assertIn("CANDIDATE_NOT_INVALIDATED", ran.stdout, "the stamp claimed to land on a manifest whose root is not an object")
        self.assert_no_candidate_anywhere_in_the_outbox()

    def test_a_recon_capture_the_job_could_not_void_stays_in_staging_and_result_json_says_where(self) -> None:
        ran, pub = self.run_recon_voided("recon-b1-held", self.RECON_STAMP_PUBLISH_FAILS, self.RECON_MARKER_PUBLISH_FAILS, self.RECON_MOVE_FAILS)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"], result["candidateQuarantined"]), (False, False, False))
        self.assertIs(result["captureStaging"]["published"], False)
        self.assertIs(result["captureStaging"]["held"], True)
        work = next((self.agent / "work").glob("reference-frame-*"))
        self.assertTrue((work / "capture-staging" / "reference-frame-candidate.json").is_file(), "the held capture is not in staging")
        self.assertFalse((pub / "capture").exists(), "a capture the job could not void was published")
        self.assert_no_candidate_anywhere_in_the_outbox()

    def test_a_proven_recon_capture_is_published_out_of_staging_and_is_indexable(self) -> None:
        ran, pub, *_ = self.run_stand_in_capture("recon-b1-released", generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line())
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["captureStaging"]["published"], result["captureStaging"]["held"]), (True, False))
        self.assertFalse((next((self.agent / "work").glob("reference-frame-*")) / "capture-staging").exists(), "the staging directory outlived its release")
        self.assertEqual(len(self._frame_provenance().index_capture_records(str(self.agent / "outbox"))), 1)

    def test_a_proven_recon_capture_that_cannot_be_published_out_of_staging_is_a_typed_failure_and_not_indexable(self) -> None:
        stuck = ("Move-Item -LiteralPath $captureOut -Destination ", "throw 'INJECTED_RELEASE_FAILURE'; Move-Item -LiteralPath $captureOut -Destination ")
        ran, pub, *_ = self.run_stand_in_capture("recon-b1-release-fails", generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(), edit=stuck)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_FAILED STEP=publishResult EXIT=223", ran.stdout)
        self.assertIn("INJECTED_RELEASE_FAILURE", ran.stdout)
        self.assert_no_candidate_anywhere_in_the_outbox()

    # --- r7 (key blockers B1 and B2 on 66e7595f; sol r6, opus r6) ---------------------------------------------------------------------------------
    # B1: r4 released a voided capture when ANY voiding layer landed. The stamp alone is not a release ticket: frame_provenance reads a manifest it cannot
    # open as "not stamped" and an absent / torn / status-less parent result as "not failed", so a first manifest read that fails transiently (a sharing
    # violation, an SMB hiccup) indexes a capture the job had voided, and build() then counts it as matched. The 'on' job releases into the outbox ONLY a
    # proven candidate; every other capture is HELD in staging whatever mix of marker, stamp and quarantine landed.
    def flaky_first_manifest_read(self):
        """frame_provenance whose first open of a candidate manifest raises PermissionError (the lock clears before the second read)."""
        fp = self._frame_provenance()
        real_open = open
        state = {"failed": False}

        def flaky_open(path, *args, **kwargs):
            if not state["failed"] and str(path).endswith("reference-frame-candidate.json"):
                state["failed"] = True
                raise PermissionError(13, "INJECTED_SHARING_VIOLATION", str(path))
            return real_open(path, *args, **kwargs)

        fp.open = flaky_open
        return fp

    def assert_held_and_never_indexed_or_counted(self, name: str, pub: Path) -> None:
        self.assertFalse((pub / "capture").exists(), "a capture that was not proven was released into the outbox")
        self.assertTrue((self.held_capture_dir() / "reference-frame.png").is_file(), "the held capture is not in staging")
        frames = self.tmp / f"frames-{name}"
        frames.mkdir()
        (frames / "frame.png").write_bytes(b"\0" * 65536)   # the stand-in app's grab: the exact bytes of the capture's image
        report = self.flaky_first_manifest_read().build(str(frames), str(self.agent / "outbox"))
        self.assertEqual((report["recordsIndexed"], report["matched"]), (0, 0), "frame_provenance indexed or counted a capture that was not proven")

    def run_recon_unproven(self, name: str, *edits: tuple[str, str], cpu: int = 480, recon: int = 0) -> tuple[subprocess.CompletedProcess, Path]:
        ran, pub, *_ = self.run_stand_in_capture(name, generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(cpu=cpu, recon=recon),
                                                 edit=edits[0] if edits else None, more_edits=tuple(edits[1:]))
        return ran, pub

    def test_b1_held_never_indexed_stamp_only_result_absent(self) -> None:
        ran, pub = self.run_recon_unproven("r7-b1-absent", self.RECON_MARKER_PUBLISH_FAILS, self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_PUBLISH_FAILS)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        self.assertFalse((pub / "result.json").exists(), "fixture is stale: the parent result was meant to be absent")
        self.assert_held_and_never_indexed_or_counted("r7-b1-absent", pub)

    def test_b1_held_never_indexed_stamp_only_result_torn(self) -> None:
        ran, pub = self.run_recon_unproven("r7-b1-torn", self.RECON_MARKER_PUBLISH_FAILS, self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_TORN)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        with self.assertRaises(ValueError):
            json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assert_held_and_never_indexed_or_counted("r7-b1-torn", pub)

    def test_b1_held_never_indexed_stamp_only_result_status_less(self) -> None:
        ran, pub = self.run_recon_unproven("r7-b1-fallback", self.RECON_MARKER_PUBLISH_FAILS, self.RESULT_PUBLISH_FAILS)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        fallback = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((fallback["failedStep"], fallback.get("status")), ("publishResult", None), "fixture is stale: expected the status-less fallback")
        self.assert_held_and_never_indexed_or_counted("r7-b1-fallback", pub)

    def test_b1_held_never_indexed_twin_marker_only(self) -> None:
        ran, pub = self.run_recon_unproven("r7-b1-twin-marker", self.RECON_STAMP_PUBLISH_FAILS, self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_PUBLISH_FAILS)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        self.assertTrue((self.held_capture_dir() / "reference-frame-candidate.invalid").is_file(), "fixture is stale: the marker was meant to land")
        self.assert_held_and_never_indexed_or_counted("r7-b1-twin-marker", pub)

    def test_b1_held_never_indexed_twin_both_fail_quarantined(self) -> None:
        ran, pub = self.run_recon_unproven("r7-b1-twin-both-fail", self.RECON_STAMP_PUBLISH_FAILS, self.RECON_MARKER_PUBLISH_FAILS, self.FALLBACK_RESULT_NOT_WRITTEN,
                                           self.RESULT_PUBLISH_FAILS)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        self.assertTrue((self.held_capture_dir() / "reference-frame-candidate.INVALID.json").is_file(), "fixture is stale: the quarantine was meant to land")
        self.assert_held_and_never_indexed_or_counted("r7-b1-twin-both-fail", pub)

    def test_b1_held_never_indexed_twin_both_landed(self) -> None:
        ran, pub = self.run_recon_unproven("r7-b1-twin-both-land", self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_PUBLISH_FAILS)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        self.assertTrue((self.held_capture_dir() / "reference-frame-candidate.invalid").is_file(), "fixture is stale: the marker was meant to land")
        self.assert_held_and_never_indexed_or_counted("r7-b1-twin-both-land", pub)

    def test_b1_held_never_indexed_the_225_door(self) -> None:
        # opus r6's second door: counters are fine (the recon is proven), a footage view changed, the marker fails, the stamp lands, the result is gone
        ran, pub = self.run_recon_unproven("r7-b1-225", self.VIEW_CHANGED, self.MARKER_PUBLISH_FAILS, self.FALLBACK_RESULT_NOT_WRITTEN, self.RESULT_PUBLISH_FAILS, cpu=0, recon=480)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        self.assert_held_and_never_indexed_or_counted("r7-b1-225", pub)

    def test_b1_held_capture_says_so_in_result_json(self) -> None:
        ran, pub = self.run_recon_unproven("r7-b1-held-says", self.RECON_MARKER_PUBLISH_FAILS)
        self.assertEqual(ran.returncode, 228, ran.stdout + ran.stderr)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["captureStaging"]["published"], result["captureStaging"]["held"]), (False, True))
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"]), (True, False))
        self.assertIn("CAPTURE_HELD_IN_STAGING", ran.stdout)
        self.assert_held_and_never_indexed_or_counted("r7-b1-held-says", pub)

    def test_b1_proven_capture_still_released(self) -> None:
        ran, pub, *_ = self.run_stand_in_capture("r7-b1-proven", generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line())
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertEqual(len(self._frame_provenance().index_capture_records(str(self.agent / "outbox"))), 1)

    # B2: the release moves the image from staging to the outbox, so the manifest the capture wrote (it names the staging image) must be rewritten to name the
    # published image. The rewrite happens WHILE the capture is still held in staging, and the release is then ONE directory rename that carries the
    # manifest and the image into the outbox together: a reader of the outbox never meets a manifest that names an image the outbox does not hold.
    def assert_published_manifest_names_the_published_image(self, name: str, log: str, *, edits: tuple[tuple[str, str], ...] = ()) -> tuple[dict, Path]:
        ran, pub, *_ = self.run_stand_in_capture(name, generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=log,
                                                 edit=edits[0] if edits else None, more_edits=tuple(edits[1:]))
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        published = pub / "capture"
        manifest_bytes = (published / "reference-frame-candidate.json").read_bytes()
        manifest = json.loads(manifest_bytes.decode("utf-8-sig"))
        named = Path(manifest["artifact"]["path"])
        norm = lambda p: os.path.normcase(os.path.normpath(str(p)))   # noqa: E731
        self.assertEqual(norm(named), norm(published / "reference-frame.png"), "the published manifest does not name the published image")
        self.assertTrue(named.is_file(), "the image the published manifest names does not exist")
        self.assertEqual(manifest["artifact"]["sha256"].lower(), hashlib.sha256(named.read_bytes()).hexdigest())
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(result["candidateSha256"], hashlib.sha256(manifest_bytes).hexdigest(), "result.json names the manifest as the capture wrote it, not as published")
        return manifest, published

    def test_b2_published_manifest_recon_readback_counter(self) -> None:
        self.assert_published_manifest_names_the_published_image("r7-b2-recon", self.gpu_summary_line(recon=480))

    def test_b2_published_manifest_texture_readback_counter(self) -> None:
        self.assert_published_manifest_names_the_published_image("r7-b2-texture", self.gpu_summary_line(recon=0, texture_readback=480))

    def test_b2_published_manifest_texture_no_readback_counter(self) -> None:
        self.assert_published_manifest_names_the_published_image("r7-b2-texture-nr", self.gpu_summary_line(recon=0, texture_no_readback=480))

    def test_b2_app_log_named_beside_published_image(self) -> None:
        manifest, published = self.assert_published_manifest_names_the_published_image("r7-b2-applog-leaf", self.gpu_summary_line())
        leaf = manifest["settings"]["appLog"]
        self.assertEqual(os.path.basename(leaf), leaf, "the capture script writes the app log as a leaf name")
        self.assertTrue((published / leaf).is_file(), "the app log the manifest names is not beside the published image")
        # the same treatment as artifact.path: a manifest that names the app log by a staging PATH names the published one after the release
        path_valued = ("$candidatePath = Join-Path $captureOut 'reference-frame-candidate.json'",
                       "$candidatePath = Join-Path $captureOut 'reference-frame-candidate.json'; $d = [IO.File]::ReadAllText($candidatePath) | ConvertFrom-Json; "
                       "$d.settings.appLog = (Join-Path $captureOut $d.settings.appLog); [IO.File]::WriteAllText($candidatePath, ($d | ConvertTo-Json -Depth 64))")
        manifest2, published2 = self.assert_published_manifest_names_the_published_image("r7-b2-applog-path", self.gpu_summary_line(), edits=(path_valued,))
        norm = lambda p: os.path.normcase(os.path.normpath(str(p)))   # noqa: E731
        self.assertEqual(norm(manifest2["settings"]["appLog"]), norm(published2 / leaf))
        self.assertTrue(Path(manifest2["settings"]["appLog"]).is_file())

    def test_b2_manifest_that_cannot_be_rewritten_is_held(self) -> None:
        ran, pub, *_ = self.run_stand_in_capture("r7-b2-unparseable", generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(), edit=self.UNPARSEABLE_MANIFEST)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        self.assertIn("CAPTURE_NOT_PUBLISHED", ran.stdout)
        self.assert_held_and_never_indexed_or_counted("r7-b2-unparseable", pub)

    def test_b2_failed_release_leaves_held_manifest_as_written(self) -> None:
        stuck = ("Move-Item -LiteralPath $captureOut -Destination ", "throw 'INJECTED_RELEASE_FAILURE'; Move-Item -LiteralPath $captureOut -Destination ")
        ran, pub, *_ = self.run_stand_in_capture("r7-b2-move-fails", generator_args=("-GpuPlaybackRecon", "on"), app_log_extra=self.gpu_summary_line(), edit=stuck)
        self.assertEqual(ran.returncode, 223, ran.stdout + ran.stderr)
        held = self.held_capture_dir()
        manifest = json.loads((held / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        norm = lambda p: os.path.normcase(os.path.normpath(str(p)))   # noqa: E731
        self.assertEqual(norm(manifest["artifact"]["path"]), norm(held / "reference-frame.png"), "the held manifest names an outbox image that was never published")
        self.assert_held_and_never_indexed_or_counted("r7-b2-move-fails", pub)

    def test_b2_rewrite_precedes_the_one_rename(self) -> None:
        # the order is the contract: rewrite while held, then a single Move-Item of the whole capture directory (image and manifest together)
        text = GENERATOR.read_text(encoding="utf-8")
        release = text[text.index("$captureMayPublish = $candidateOk"):text.index("if ($captureStaging.held) { Say \"CAPTURE_HELD_IN_STAGING")]
        self.assertLess(release.index("Publish-AttrCudaText -Path $candidatePath"), release.index("Move-Item -LiteralPath $captureOut"))
        self.assertEqual(release.count("Move-Item"), 1)

    def test_b1_release_rule_is_proven_only(self) -> None:
        text = GENERATOR.read_text(encoding="utf-8")
        release = text[text.index("$captureMayPublish = $candidateOk"):text.index("if ($captureStaging.held) { Say \"CAPTURE_HELD_IN_STAGING")]
        for stale in ("$candidateInvalidated -eq $true", "$candidateInvalidMarker -eq $true", "candidateMarkerPath -PathType Leaf", "-not (Test-Path -LiteralPath $candidatePath"):
            self.assertNotIn(stale, release, f"the release still lets {stale!r} open the outbox for a capture that is not proven")

    def test_a_recon_on_capture_with_the_real_counters_and_a_trailing_source_location_is_still_a_candidate(self) -> None:
        # the gate must not turn a harmless suffix into a false refusal: the location here carries no counter-shaped token
        ran, pub, *_ = self.run_stand_in_capture("recon-suffix-ok", generator_args=("-GpuPlaybackRecon", "on"),
                                                 app_log_extra=self.gpu_summary_line(suffix=" (C:/build x/platform/qt/MainWindow.cpp:31715)"))
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["status"], result["gpuReconEvidence"]["cpuFrames"], result["gpuReconEvidence"]["reconFrames"]), ("candidate-unreviewed", 0, 480))

    def test_a_default_job_does_not_read_the_gpu_summary_and_still_passes_with_cpu_frames(self) -> None:
        # off = CPU reconstruction is legitimate: the evidence gate belongs to 'on' only
        ran, pub, *_ = self.run_stand_in_capture("reconoff-cpu", app_log_extra=self.gpu_summary_line(cpu=480, recon=0))
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertNotIn("gpuReconEvidence", result)
        self.assertNotIn("reconEvidence", result["steps"])

    def test_a_default_job_launches_the_app_with_the_recon_off_and_result_json_names_off(self) -> None:
        # REFERENCE-FRAME-OFF-JOB-AMBIENT-RECON-ENV-1: with nothing ambient, the app of a default job still gets the recon switch at '0' and nothing else
        probe = self.tmp / "recon-off-env.txt"
        clean = {key: value for key, value in os.environ.items() if not key.upper().startswith(("MLVAPP_GPU_PLAYBACK_RECON", "MLVAPP_GPU_EXPORT"))}
        with unittest.mock.patch.dict(os.environ, clean, clear=True):
            ran, pub, _part, _sha, _args, _marker = self.run_stand_in_capture("reconoff", env_probe=probe)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        # (r4: the probe records every MLVAPP_* variable now, so the recon and raw-worker switches are picked out of it)
        recon_env = {key: value for key, value in self.probed_env(probe).items() if key.upper().startswith(("MLVAPP_GPU_PLAYBACK_RECON", "MLVAPP_GPU_EXPORT"))}
        self.assertEqual(recon_env, {"MLVAPP_GPU_PLAYBACK_RECON": "0", "MLVAPP_GPU_EXPORT": "0"},
                         "a default job passed a recon variable other than the off values to the app")
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(result["captureParameters"]["gpuPlaybackRecon"], "off")
        manifest = json.loads((pub / "capture" / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertEqual([name for name in manifest["settings"]["envApplied"] if name.startswith("MLVAPP_GPU_PLAYBACK_RECON")], ["MLVAPP_GPU_PLAYBACK_RECON"])

    # --- REFERENCE-FRAME-OFF-JOB-AMBIENT-RECON-ENV-1 (defect A2 of REFERENCE-FRAME-GPU-PLAYBACK-RECON-ARG-1): an 'off' job never inherits the recon --------
    # The venue agent's own environment is the job's environment. With MLVAPP_GPU_PLAYBACK_RECON=1 in it, an 'off' job used to hand the app the
    # GPU recon (the capture script sets only the keys it is given) while it recorded the capture under the 'off' identity, so the reference frame
    # carried the wrong identity. The off job now sets the off value ("0", the app's explicit off: an EMPTY value falls back to the OpenGL compute
    # route, MainWindow.cpp playback_recon_requested_by_environment) for the app child itself, and result.json says 'off'.
    # adversary A1 on fb67a3b2: the raw worker's own CUDA recon switch (MLVAPP_GPU_EXPORT, with its trusted/backend companions) is ambient too
    AMBIENT_RECON_ON = {"MLVAPP_GPU_PLAYBACK_RECON": "1", "MLVAPP_GPU_PLAYBACK_RECON_BACKEND": "cuda",
                        "MLVAPP_GPU_EXPORT": "1", "MLVAPP_GPU_EXPORT_TRUSTED": "1", "MLVAPP_GPU_EXPORT_BACKEND": "cuda"}

    def test_an_off_job_overrides_an_inherited_gpu_playback_recon_so_the_app_runs_with_it_off(self) -> None:
        probe = self.tmp / "recon-off-ambient-env.txt"
        ran, pub, _part, _sha, _args, _marker = self.run_stand_in_capture("reconoff-ambient", env_probe=probe, inherited_env=self.AMBIENT_RECON_ON)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        env = self.probed_env(probe)
        self.assertEqual(env.get("MLVAPP_GPU_PLAYBACK_RECON"), "0",
                         f"an 'off' job let the venue's ambient MLVAPP_GPU_PLAYBACK_RECON reach the app: {env}")
        self.assertEqual(env.get("MLVAPP_GPU_EXPORT"), "0", f"an 'off' job let the venue's ambient raw-worker GPU switch reach the app: {env}")
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(result["captureParameters"].get("gpuPlaybackRecon"), "off", "result.json does not record the recon identity the capture ran under")
        manifest = json.loads((pub / "capture" / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertIn("MLVAPP_GPU_PLAYBACK_RECON", manifest["settings"]["envApplied"])
        self.assertIn("MLVAPP_PLAYBACK_QUALITY_MODE", manifest["settings"]["envApplied"], "the profile's quality mode was lost beside the off value")

    def test_an_on_job_still_runs_the_recon_whatever_the_ambient_value(self) -> None:
        probe = self.tmp / "recon-on-ambient-env.txt"
        ran, pub, *_ = self.run_stand_in_capture("reconon-ambient", generator_args=("-GpuPlaybackRecon", "on"), env_probe=probe,
                                                 app_log_extra=self.gpu_summary_line(), inherited_env={"MLVAPP_GPU_PLAYBACK_RECON": "0"})
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertEqual(self.probed_env(probe).get("MLVAPP_GPU_PLAYBACK_RECON"), "1")
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(result["captureParameters"]["gpuPlaybackRecon"], "on")

    def capture_swap(self, anchor: str, replacement: str) -> tuple[str, str]:
        """An edit of the emitted job that swaps its bundled capture script for the committed one with `anchor` replaced (its baked sha256 too, so the job's
        own bundle verification passes): the stand-in for a tooling commit whose capture script the generator's static check cannot judge."""
        committed = _git("show", f"{self.head}:{CLOSURE[0]}")
        text = committed.decode("utf-8")
        self.assertEqual(text.count(anchor), 1, f"capture mutation anchor vanished: {anchor}")
        mutated = text.replace(anchor, replacement).encode("utf-8")
        old = f"sha256 = '{hashlib.sha256(committed).hexdigest()}'; base64 = '{base64.b64encode(committed).decode('ascii')}'"
        new = f"sha256 = '{hashlib.sha256(mutated).hexdigest()}'; base64 = '{base64.b64encode(mutated).decode('ascii')}'"
        return old, new

    def test_an_off_job_sets_the_recon_off_for_the_app_even_when_the_capture_script_drops_the_off_values(self) -> None:
        # adversary A5 on cc0944cb, its own input: the capture declares [hashtable]$ExtraEnv (so the static check passes) but applies only the quality mode,
        # and the venue's environment carries the recon ON. The off values were only REQUESTED of the capture through -ExtraEnv; the job now sets them in its
        # own process before it launches the capture, so the capture's child (the app) inherits them whatever the capture does with -ExtraEnv.
        probe = self.tmp / "recon-off-dropped-env.txt"
        drop = self.capture_swap("foreach ($k in $ExtraEnv.Keys) {", "foreach ($k in @($ExtraEnv.Keys | Where-Object { $_ -ceq 'MLVAPP_PLAYBACK_QUALITY_MODE' })) {")
        ran, pub, *_ = self.run_stand_in_capture("reconoff-dropped", more_edits=(drop,), env_probe=probe, inherited_env=self.AMBIENT_RECON_ON)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        env = self.probed_env(probe)
        self.assertEqual((env.get("MLVAPP_GPU_PLAYBACK_RECON"), env.get("MLVAPP_GPU_EXPORT")), ("0", "0"),
                         f"an 'off' job whose capture dropped the off values let the venue's ambient recon reach the app: {env}")
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(result["captureParameters"]["gpuPlaybackRecon"], "off")

    def test_an_off_job_removes_every_inherited_app_variable_before_the_capture_launches(self) -> None:
        # adversary A1 on ecf8ffd5, its own input, and its class: the app reads more of its environment than the two recon switches. An inherited
        # MLVAPP_AUTOMATION_SETTINGS_DIR points it at a settings store whose preset ([PerformanceProfiling] CudaPlaybackProfilingEnabled=true) it applies after
        # launch, over the '0'; an inherited quality mode or scale factor (pass-3 A5, pass-4 A6) changes the frame; and a knob added to the app tomorrow is
        # ambient too. The off job removes EVERY inherited MLVAPP_* variable from its own process (except the hub's CI-fixture guard, which the capture
        # script's and the app's hub-host guards read) before it sets the two switches off and launches the capture.
        probe = self.tmp / "recon-off-scrub-env.txt"
        preset = self.tmp / "BenchFixture-preset"
        preset.mkdir(exist_ok=True)
        (preset / "MLVApp.ini").write_text("[PerformanceProfiling]\nCudaPlaybackProfilingEnabled=true\n", encoding="ascii")
        ambient = {"MLVAPP_AUTOMATION_SETTINGS_DIR": str(preset), "MLVAPP_PLAYBACK_SCALE_FACTOR": "2", "MLVAPP_PLAYBACK_QUALITY_MODE": "ambientsentinel",
                   "MLVAPP_SOME_FUTURE_KNOB": "ambient-sentinel", **self.AMBIENT_RECON_ON}
        ran, pub, *_ = self.run_stand_in_capture("reconoff-scrub", env_probe=probe, inherited_env=ambient)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        env = self.probed_env(probe)
        leaked = {key: value for key, value in env.items() if key.upper() in {k.upper() for k in ambient} and ambient.get(key) == value}
        self.assertEqual(leaked, {}, f"an 'off' job let the venue's ambient MLVAPP_* environment reach the app: {env}")
        # REMOVED, not set empty (PowerShell hands $null to a .NET string parameter as '', which leaves an empty variable behind)
        for removed in ("MLVAPP_AUTOMATION_SETTINGS_DIR", "MLVAPP_PLAYBACK_SCALE_FACTOR", "MLVAPP_SOME_FUTURE_KNOB"):
            self.assertNotIn(removed, env, f"an inherited {removed} reached the app (even empty): {env}")
        for companion in ("MLVAPP_GPU_PLAYBACK_RECON_BACKEND", "MLVAPP_GPU_EXPORT_TRUSTED", "MLVAPP_GPU_EXPORT_BACKEND"):
            self.assertNotIn(companion, env, f"an inherited recon companion reached the app: {env}")
        self.assertEqual((env.get("MLVAPP_GPU_PLAYBACK_RECON"), env.get("MLVAPP_GPU_EXPORT")), ("0", "0"), env)
        self.assertEqual(env.get("MLVAPP_HUB_PLAYBACK_CI_FIXTURE"), "CI_FIXTURE_ONLY", "the hub's CI-fixture guard was removed with the ambient variables")
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(result["captureParameters"]["gpuPlaybackRecon"], "off")

    def run_scrub_guard_case(self, label: str, inherited: dict[str, str]) -> tuple[subprocess.CompletedProcess, str, Path, Path]:
        """One off job end to end with `inherited` in the venue's environment, on a fresh agent root; returns (ran, the capture's stdout, the app's env
        probe, the app's argv file). The probe and the argv file exist only if the app was launched."""
        self.agent = self.tmp / f"agent-scrub-guard-{label}"
        (self.agent / "cache").mkdir(parents=True)
        (self.tmp / "stand-in-app" / "app-args.json").unlink(missing_ok=True)
        probe = self.tmp / f"scrub-guard-{label}-env.txt"
        ran, pub, _part, _sha, args_file, _marker = self.run_stand_in_capture(f"scrub-guard-{label}", env_probe=probe, inherited_env=inherited)
        captured = pub / "capture-stdout.txt"
        said = captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"
        return ran, said, probe, args_file

    def test_an_off_job_still_refuses_an_inherited_variable_the_capture_script_refuses(self) -> None:
        # r14, adversary r13 pass-2 A1 on b3b1a1c5, its own inputs: the capture script refuses (exit 44, gui-smoke-length-gate.ps1 Test-GuiSmokeParentEnvironment)
        # an inherited MLVAPP_AUTOPLAY_* variable, MLVAPP_PLAY_PACE_MODE and MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR, by name, whatever the value. The off job's scrub
        # removed each name from its own process before the capture started, so the capture no longer saw it and the same request ran the app. The job now
        # judges the names it removed with the verified bundle's own guard before it launches anything: the refusal is the capture's line and exit 44.
        for name in ("MLVAPP_AUTOPLAY_DIAGNOSTIC", "MLVAPP_PLAY_PACE_MODE", "MLVAPP_F3_DISABLE_CUT_RANGE_REPAIR"):
            with self.subTest(name=name):
                ran, said, probe, args_file = self.run_scrub_guard_case(name.lower(), {name: "0", "MLVAPP_SOME_FUTURE_KNOB": "ambient-sentinel"})
                self.assertEqual(ran.returncode, 44, f"adversary r13 pass-2 A1: an 'off' job ran a request the capture refuses ({name}): " + ran.stdout + ran.stderr + said)
                self.assertIn(f"CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env={name}", said)
                self.assertFalse(probe.exists(), f"the app was launched under an inherited {name}")
                self.assertFalse(args_file.exists(), f"the app was launched under an inherited {name}")

    def test_the_scrub_guard_holds_whatever_the_other_scrubbed_names_are(self) -> None:
        # r14, adversary r14 pass on da9ee82f A2 and A3, their own inputs, against the first form of the A1 fix (the scrubbed names written into the capture's
        # command line): A2, 500 benign names MLVAPP_UNUSED_<0000..0499>_ + 39 X beside MLVAPP_PLAY_PACE_MODE=0 made the command line too long to start, so the
        # guard never returned 44; A3, a benign MLVAPP_LABEL_O’Brien=1 (U+2019, which PowerShell reads as a single quote) broke the command's parse, so
        # neither the guard nor the capture ran. No scrubbed name reaches any command line now; the guard judges them in the job's own process.
        many = {f"MLVAPP_UNUSED_{index:04d}_" + "X" * 39: "1" for index in range(500)}
        quote = {"MLVAPP_LABEL_O’Brien": "1"}
        for label, inherited, refused in (("a2-many-long-names-and-pace-mode", {**many, "MLVAPP_PLAY_PACE_MODE": "0"}, True),
                                           ("a2-control-many-long-names-alone", many, False),
                                           ("a3-quote-name-and-pace-mode", {**quote, "MLVAPP_PLAY_PACE_MODE": "0"}, True),
                                           ("a3-control-quote-name-alone", quote, False)):
            with self.subTest(label=label):
                ran, said, probe, args_file = self.run_scrub_guard_case(label, inherited)
                if refused:
                    self.assertEqual(ran.returncode, 44, f"{label}: the capture's refusal of MLVAPP_PLAY_PACE_MODE was lost: " + ran.stdout + ran.stderr + said)
                    self.assertIn("CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env=MLVAPP_PLAY_PACE_MODE", said)
                    self.assertFalse(args_file.exists(), f"{label}: the app was launched")
                else:
                    self.assertEqual(ran.returncode, 0, f"{label}: benign scrubbed names alone stopped the capture: " + ran.stdout + ran.stderr + said)
                    env = self.probed_env(probe)
                    self.assertEqual([key for key in env if key.upper().startswith(("MLVAPP_UNUSED_", "MLVAPP_LABEL_"))], [], f"{label}: a scrubbed name reached the app")

    def capture_swap_entry(self, anchor: str, replacement: str) -> tuple[str, str]:
        """A job-text edit that swaps the bundle's capture-reference-frame.ps1 for one with `anchor` replaced (a tooling commit whose capture differs; the
        replacement keeps the line count, so the lines the generator baked from the committed capture still name the same statements)."""
        committed = _git("show", f"{self.head}:{CLOSURE[0]}")
        text = committed.decode("utf-8")
        self.assertEqual(text.count(anchor), 1, f"capture mutation anchor vanished: {anchor}")
        self.assertNotIn("\n", replacement.replace(anchor, ""), "a capture swap must keep the line count")
        mutated = text.replace(anchor, replacement).encode("utf-8")
        old = f"sha256 = '{hashlib.sha256(committed).hexdigest()}'; base64 = '{base64.b64encode(committed).decode('ascii')}'"
        new = f"sha256 = '{hashlib.sha256(mutated).hexdigest()}'; base64 = '{base64.b64encode(mutated).decode('ascii')}'"
        return old, new

    def test_the_capture_runs_once_and_its_own_pre_guard_outcome_is_the_jobs(self) -> None:
        # r18, adversary r18 pass A1 and A2 on 9bf0733a, their own inputs: the r18 judge ran the capture's prefix in a child of its own and then the capture
        # again, so (A1) a capture that creates a file CreateNew in its -OutDir before its guard failed its second run, and (A2) a capture's own exit before
        # its guard (41 here; 3 and 17 are the committed ones) became 227 captureSetup, losing its code and output. The capture now runs ONCE, with the
        # inherited names, and scrubs them in its own process right after its guard; its outcome is the job's. Control: the same pre-guard rule not met.
        # (r19, r19 pass A1, A2, A3 on d83e92e5: before its guard the capture sees that an inherited name is there, never its value, so the rule reads
        # whether MLVAPP_TEST_LABEL was inherited, and the control inherits another name.)
        out_dir_line = "New-Item -ItemType Directory -Force -Path $OutDir | Out-Null"
        stop_line = "$ErrorActionPreference = 'Stop'"
        rule = "; if ($null -ne $env:MLVAPP_TEST_LABEL) { Write-Output 'CAPTURE: REFUSED - PRE_GUARD_REFUSAL'; exit 41 }"
        cases = (("a1-9bf0733a-create-new-before-the-guard", out_dir_line,
                  out_dir_line + "; [IO.File]::Open((Join-Path $OutDir 'capture-metadata.ready'), [IO.FileMode]::CreateNew).Dispose()", {"MLVAPP_TEST_LABEL": "sample"}, 0),
                 ("a2-9bf0733a-pre-guard-exit", stop_line, stop_line + rule, {"MLVAPP_TEST_LABEL": "sample"}, 41),
                 ("control-a2-pre-guard-rule-not-met", stop_line, stop_line + rule, {"MLVAPP_TEST_OTHER": "sample"}, 0))
        for label, anchor, replacement, inherited, expected in cases:
            with self.subTest(label=label):
                self.agent = self.tmp / f"agent-once-{label}"
                (self.agent / "cache").mkdir(parents=True)
                (self.tmp / "stand-in-app" / "app-args.json").unlink(missing_ok=True)
                ran, pub, _part, _sha, args_file, _marker = self.run_stand_in_capture(f"once-{label}", more_edits=(self.capture_swap_entry(anchor, replacement),),
                                                                                      inherited_env=inherited)
                captured = pub / "capture-stdout.txt"
                said = captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"
                self.assertEqual(ran.returncode, expected, f"adversary r18 on 9bf0733a ({label}): " + ran.stdout + ran.stderr + said)
                if expected == 0:
                    self.assertTrue(args_file.exists(), f"{label}: the capture did not launch the app")
                else:
                    self.assertIn("CAPTURE: REFUSED - PRE_GUARD_REFUSAL", said, f"{label}: the capture's own output was lost")
                    result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
                    self.assertEqual(result["steps"].get("capture"), expected, f"{label}: result.json does not record the capture's own code: {result}")
                    self.assertFalse(args_file.exists(), f"{label}: the app was launched")

    def tools_repo_with_capture_line(self, label: str, line: str) -> Path:
        """A clone whose HEAD (the tooling commit the generator bundles and reads) carries the committed capture with `line` added right before its gate
        dot-source, so before its guard: the generator judges THAT capture, as it would for such a tooling commit on a venue."""
        clone = self.tmp / f"tools-{label}"
        self.clone_fixture_repo(clone, self.head)
        rel = "tools/profiling/capture-reference-frame.ps1"
        text = (clone / rel).read_bytes().decode("utf-8")
        load = ". (Join-Path $PSScriptRoot 'gui-smoke-length-gate.ps1')"
        self.assertEqual(text.count(load), 1, "capture gate-load anchor vanished")
        newline = "\r\n" if "\r\n" in text else "\n"
        (clone / rel).write_bytes(text.replace(load, line + newline + load).encode("utf-8"))
        subprocess.run(["git", "-C", str(clone), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "commit", "-q", "-a", "-m", label], check=True)
        return clone

    def run_pre_guard_case(self, label: str, line: str, inherited: dict[str, str]) -> tuple[subprocess.CompletedProcess, str, Path, Path, Path]:
        """One off job end to end, generated from a tooling commit whose capture runs `line` before its guard, with `inherited` in the venue's
        environment; returns (ran, the capture's stdout, the app's env probe, the app's argv file, the published folder)."""
        self.agent = self.tmp / f"agent-pre-guard-{label}"
        (self.agent / "cache").mkdir(parents=True)
        (self.tmp / "stand-in-app" / "app-args.json").unlink(missing_ok=True)
        probe = self.tmp / f"pre-guard-{label}-env.txt"
        ran, pub, _part, _sha, args_file, _marker = self.run_stand_in_capture(f"pre-guard-{label}", env_probe=probe, inherited_env=inherited,
                                                                              tools_repo=self.tools_repo_with_capture_line(label, line))
        captured = pub / "capture-stdout.txt"
        return ran, (captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"), probe, args_file, pub

    def test_what_the_capture_does_with_an_inherited_name_before_its_guard_decides_nothing_the_app_inherits(self) -> None:
        # r19, adversary r19 pass A1 and A2 on d83e92e5, their own inputs and their class: the r18 scrub kept every MLVAPP_* name the generator read the
        # capture as writing BY NAME, a static guess. A1: a mere READ of 'env:MLVAPP_PLAYBACK_SCALE_FACTOR' counted as a write, so the inherited scale factor
        # was kept for the app. A2: a write the scan missed ([Environment]::SetEnvironmentVariable('MLVAPP_PLAYBACK_SCALE_FACTOR', '2')) was removed when the
        # value it wrote equalled the inherited one, and kept when nothing was inherited. Sibling: a pre-guard copy of an inherited value into a name the
        # capture writes ($env:MLVAPP_TEST_COPY) carried the ambient value to the app under another name. Control: a capture that removes an inherited
        # name before its guard leaves it removed (its guard never sees it, so the request it accepts runs).
        scale = "MLVAPP_PLAYBACK_SCALE_FACTOR"
        cases = (("a1-d83e92e5-read-only", f"$null = Get-Item -LiteralPath 'env:{scale}' -ErrorAction SilentlyContinue", {scale: "2"}, 0, {scale: None}),
                 ("a2-d83e92e5-literal-setter-inherited-equal", f"[Environment]::SetEnvironmentVariable('{scale}', '2')", {scale: "2"}, 0, {scale: "2"}),
                 ("control-a2-literal-setter-nothing-inherited", f"[Environment]::SetEnvironmentVariable('{scale}', '2')", {"MLVAPP_TEST_LABEL": "idle"}, 0, {scale: "2"}),
                 ("sibling-pre-guard-copy-of-an-inherited-value", "$env:MLVAPP_TEST_COPY = [string]$env:MLVAPP_SOME_FUTURE_KNOB",
                  {"MLVAPP_SOME_FUTURE_KNOB": "ambient-sentinel"}, 0, {"MLVAPP_SOME_FUTURE_KNOB": None}),
                 ("control-pre-guard-removal-stays-removed", "Remove-Item -LiteralPath 'env:MLVAPP_PLAY_PACE_MODE' -ErrorAction SilentlyContinue",
                  {"MLVAPP_PLAY_PACE_MODE": "0"}, 0, {"MLVAPP_PLAY_PACE_MODE": None}))
        for label, line, inherited, expected_rc, expected_env in cases:
            with self.subTest(label=label):
                ran, said, probe, args_file, _pub = self.run_pre_guard_case(label, line, inherited)
                self.assertEqual(ran.returncode, expected_rc, f"adversary r19 on d83e92e5 ({label}): " + ran.stdout + ran.stderr + said)
                self.assertTrue(args_file.exists(), f"{label}: the capture did not launch the app")
                env = self.probed_env(probe)
                for name, value in expected_env.items():
                    self.assertEqual(env.get(name), value, f"adversary r19 on d83e92e5 ({label}): {name} reached the app as {env.get(name)!r}: {env}")
                self.assertNotIn("ambient-sentinel", json.dumps(env), f"{label}: an inherited value reached the app under some name: {env}")

    def test_a_process_the_capture_starts_before_its_guard_is_its_own_and_inherits_no_ambient_value(self) -> None:
        # r19, adversary r19 pass A3 on d83e92e5, its own input and its class: the r18 Start-Process breakpoint refused (231, then the job's 199) ANY
        # Start-Process before the scrub, so a capture that runs a version probe before its guard and then exits 42 itself lost its own code and output.
        # Sibling: the same probe followed by the normal capture (the app runs, exit 0). Before its guard the capture now holds no inherited value at all,
        # so a process it starts there needs no refusal: the probe below records the MLVAPP_* environment it was started with, and no ambient value is in it.
        child_env = self.tmp / "pre-guard-probe-child-env.txt"
        probe_line = "Start-Process -FilePath (Join-Path $PSHOME 'pwsh.exe') -ArgumentList '-Version' -NoNewWindow -Wait"
        record_line = f"Start-Process -FilePath $env:ComSpec -ArgumentList '/c', 'set MLVAPP_ > \"{child_env}\"' -NoNewWindow -Wait"
        cases = (("a3-d83e92e5-probe-then-own-exit", probe_line + "; Write-Output 'CAPTURE: REFUSED - PRE_GUARD_PROBE'; exit 42", 42),
                 ("sibling-probe-then-capture", probe_line + "; " + record_line, 0))
        for label, line, expected in cases:
            with self.subTest(label=label):
                ran, said, _probe, args_file, pub = self.run_pre_guard_case(label, line, {"MLVAPP_SOME_FUTURE_KNOB": "ambient-sentinel"})
                self.assertEqual(ran.returncode, expected, f"adversary r19 A3 on d83e92e5 ({label}): " + ran.stdout + ran.stderr + said)
                self.assertNotIn("REFERENCE_FRAME_SCRUB_NOT_DONE_BEFORE_LAUNCH", said, f"{label}: a pre-guard process was refused")
                result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
                self.assertEqual(result["steps"].get("capture"), expected, f"{label}: result.json does not record the capture's own code: {result}")
                if expected == 42:
                    self.assertIn("CAPTURE: REFUSED - PRE_GUARD_PROBE", said, f"{label}: the capture's own output was lost")
                    self.assertFalse(args_file.exists(), f"{label}: the app was launched")
                else:
                    self.assertTrue(args_file.exists(), f"{label}: the capture did not launch the app")
                    recorded = child_env.read_text(encoding="utf-8", errors="replace") if child_env.exists() else "<not recorded>"
                    self.assertTrue(child_env.exists(), f"{label}: the pre-guard child did not run")
                    self.assertNotIn("ambient-sentinel", recorded, f"{label}: a process started before the guard inherited an ambient value: {recorded}")

    def guard_swap(self, anchor: str, replacement: str) -> tuple[str, str]:
        """capture_swap for the bundle's gui-smoke-length-gate.ps1 (the guard the off job dot-sources): the stand-in for a tooling commit whose guard differs."""
        committed = _git("show", f"{self.head}:{CLOSURE[1]}")
        text = committed.decode("utf-8")
        self.assertEqual(text.count(anchor), 1, f"guard mutation anchor vanished: {anchor}")
        mutated = text.replace(anchor, replacement).encode("utf-8")
        old = f"sha256 = '{hashlib.sha256(committed).hexdigest()}'; base64 = '{base64.b64encode(committed).decode('ascii')}'"
        new = f"sha256 = '{hashlib.sha256(mutated).hexdigest()}'; base64 = '{base64.b64encode(mutated).decode('ascii')}'"
        return old, new

    def test_the_scrub_guard_judges_the_inherited_values_not_empty_stand_ins(self) -> None:
        # r15, adversary r14 pass A2 on d9749c9e, its own input: a pinned guard whose pace rule judges the VALUE (it refuses MLVAPP_PLAY_PACE_MODE only when it
        # is exactly '1', reading $Environment[$name] when it is handed a table) returned OK, because the job handed it '' for every scrubbed name, and the
        # job launched the capture without the variable the capture would have refused. The job now hands the guard the real inherited values, in process.
        # The control: the same guard with the value '0' accepts, so the app runs.
        anchor = "        if (([string]$name).ToUpperInvariant() -eq $script:GuiSmokePaceModeEnvironment) {"
        # r15, adversary r15 pass A2 on eabe7234, its own input: the pace branch writes its refusal record and then an OK record. The capture refuses
        # (it reads its call's whole output, `$envGate.verdict -ne 'OK'`); the job read only the last record and launched without the variable.
        two_records = (anchor + "\n            [pscustomobject]@{ verdict = 'PASS_THROUGH_REFUSED'; option = 'MLVAPP_PLAY_PACE_MODE'; "
                       "message = 'PASS_THROUGH_REFUSED (env=MLVAPP_PLAY_PACE_MODE reason=two-records)' }\n"
                       "            return [pscustomobject]@{ verdict = 'OK'; option = ''; message = 'OK' }\n        }\n        if ($false) {")
        self.agent = self.tmp / "agent-scrub-value-a2-two-records"
        (self.agent / "cache").mkdir(parents=True)
        (self.tmp / "stand-in-app" / "app-args.json").unlink(missing_ok=True)
        ran, pub, _part, _sha, args_file, _marker = self.run_stand_in_capture("scrub-value-a2-two-records", more_edits=(self.guard_swap(anchor, two_records),),
                                                                              inherited_env={"MLVAPP_PLAY_PACE_MODE": "1"})
        captured = pub / "capture-stdout.txt"
        said = captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"
        with self.subTest(label="a2-two-records"):
            self.assertEqual(ran.returncode, 44, "adversary r15 A2 on eabe7234: a refusal record followed by an OK record was admitted: " + ran.stdout + ran.stderr + said)
            self.assertIn("CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env=MLVAPP_PLAY_PACE_MODE reason=two-records)", said)
            self.assertFalse(args_file.exists(), "a2-two-records: the app was launched")
        # r15, adversary r15 pass on 600d8ea2, their own inputs. A1: the gate script writes a record while it LOADS (outside the guard); the capture's dot-source
        # line stands outside its calls, so a benign inherited name still runs. A2: the guard refuses only on its NO-argument call, reading the process
        # environment (a label the capture's own no-argument call would see when nothing is scrubbed); the job now makes that call too, before the names are
        # removed, so the refusal is kept.
        param_line = "    param([hashtable]$Environment = $null)"
        cases = (("a1-600d8ea2-load-record", "function Test-GuiSmokeParentEnvironment {",
                  "[pscustomobject]@{ verdict = 'INFO'; message = 'gate loaded' }\nfunction Test-GuiSmokeParentEnvironment {", {"MLVAPP_UNUSED": "1"}, False),
                 ("a2-600d8ea2-no-argument-call", param_line,
                  param_line + "\n    if ($null -eq $Environment -and $env:MLVAPP_TEST_LABEL -ceq 'busy') { return [pscustomobject]@{ verdict = 'PASS_THROUGH_REFUSED'; "
                  "message = 'PASS_THROUGH_REFUSED (env=MLVAPP_TEST_LABEL reason=fixture-busy)' } }", {"MLVAPP_TEST_LABEL": "busy"}, True),
                 ("control-a2-600d8ea2-other-label", param_line,
                  param_line + "\n    if ($null -eq $Environment -and $env:MLVAPP_TEST_LABEL -ceq 'busy') { return [pscustomobject]@{ verdict = 'PASS_THROUGH_REFUSED'; "
                  "message = 'PASS_THROUGH_REFUSED (env=MLVAPP_TEST_LABEL reason=fixture-busy)' } }", {"MLVAPP_TEST_LABEL": "idle"}, False))
        for label, case_anchor, replacement, inherited, refused in cases:
            with self.subTest(label=label):
                self.agent = self.tmp / f"agent-scrub-value-{label}"
                (self.agent / "cache").mkdir(parents=True)
                (self.tmp / "stand-in-app" / "app-args.json").unlink(missing_ok=True)
                ran, pub, _part, _sha, args_file, _marker = self.run_stand_in_capture(f"scrub-value-{label}", more_edits=(self.guard_swap(case_anchor, replacement),),
                                                                                      inherited_env=inherited)
                captured = pub / "capture-stdout.txt"
                said = captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"
                if refused:
                    self.assertEqual(ran.returncode, 44, f"{label}: the capture's refusal was lost: " + ran.stdout + ran.stderr + said)
                    self.assertIn("CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env=MLVAPP_TEST_LABEL reason=fixture-busy)", said)
                    self.assertFalse(args_file.exists(), f"{label}: the app was launched")
                else:
                    self.assertEqual(ran.returncode, 0, f"{label}: a request the capture accepts was refused: " + ran.stdout + ran.stderr + said)
        value_rule = ("        $paceValue = if ($null -ne $Environment) { [string]$Environment[$name] } else { [string][System.Environment]::GetEnvironmentVariable([string]$name) }\n"
                      "        if (([string]$name).ToUpperInvariant() -eq $script:GuiSmokePaceModeEnvironment -and $paceValue -ceq '1') {")
        for label, value, refused in (("value-one-refused", "1", True), ("control-value-zero-accepted", "0", False)):
            with self.subTest(label=label):
                self.agent = self.tmp / f"agent-scrub-value-{label}"
                (self.agent / "cache").mkdir(parents=True)
                (self.tmp / "stand-in-app" / "app-args.json").unlink(missing_ok=True)
                probe = self.tmp / f"scrub-value-{label}-env.txt"
                ran, pub, _part, _sha, args_file, _marker = self.run_stand_in_capture(f"scrub-value-{label}", more_edits=(self.guard_swap(anchor, value_rule),),
                                                                                      env_probe=probe, inherited_env={"MLVAPP_PLAY_PACE_MODE": value})
                captured = pub / "capture-stdout.txt"
                said = captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"
                if refused:
                    self.assertEqual(ran.returncode, 44, "adversary r14 A2 on d9749c9e: the guard was handed an empty value and the job ran a request the pinned "
                                     "capture refuses: " + ran.stdout + ran.stderr + said)
                    self.assertIn("CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env=MLVAPP_PLAY_PACE_MODE", said)
                    self.assertFalse(args_file.exists(), f"{label}: the app was launched")
                else:
                    self.assertEqual(ran.returncode, 0, f"{label}: a value the pinned guard accepts stopped the capture: " + ran.stdout + ran.stderr + said)
                    self.assertNotIn("MLVAPP_PLAY_PACE_MODE", self.probed_env(probe), f"{label}: the scrubbed name reached the app")

    def test_the_scrub_guard_judges_a_name_the_job_also_sets_at_the_value_the_capture_would_hold(self) -> None:
        # r17, adversary r16 pass A2 on cf62b0fa, its own input and its class: the capture sets every -ExtraEnv key in its own process before its two guard
        # calls (capture-reference-frame.ps1: Set-Item env: for each key, then the no-argument call and the call with the -ExtraEnv table), so an inherited
        # value of a name the job's -ExtraEnv also sets never reaches its guard. The off job judged the inherited value (MLVAPP_PLAYBACK_QUALITY_MODE=2 where
        # the profile sets 1) and refused (44) a request the capture accepts. Swept over every name the off job's -ExtraEnv sets (the profile's quality mode
        # and both recon switches) and over which call the bundled guard judges (the table, the process environment of the no-argument call, both). Control:
        # an inherited name the job does NOT set is still judged at its inherited value and refused.
        param_line = "    param([hashtable]$Environment = $null)"

        def rule(name: str, calls: str) -> str:
            read = {"both": f"$judged = if ($null -eq $Environment) {{ [System.Environment]::GetEnvironmentVariable('{name}') }} else {{ $Environment['{name}'] }}",
                    "table": f"$judged = if ($null -eq $Environment) {{ $null }} else {{ $Environment['{name}'] }}",
                    "process": f"$judged = if ($null -eq $Environment) {{ [System.Environment]::GetEnvironmentVariable('{name}') }} else {{ $null }}"}[calls]
            return (param_line + f"\n    {read}\n    if ([string]$judged -ceq 'ambient-sentinel') {{ return [pscustomobject]@{{ verdict = 'PASS_THROUGH_REFUSED'; "
                    f"message = 'PASS_THROUGH_REFUSED (env={name} reason=inherited-value)' }} }}")
        cases = (("quality-both", "MLVAPP_PLAYBACK_QUALITY_MODE", "both", False),
                 ("quality-table", "MLVAPP_PLAYBACK_QUALITY_MODE", "table", False),
                 ("quality-process", "MLVAPP_PLAYBACK_QUALITY_MODE", "process", False),
                 ("recon-both", "MLVAPP_GPU_PLAYBACK_RECON", "both", False),
                 ("export-both", "MLVAPP_GPU_EXPORT", "both", False),
                 ("control-label-not-set-by-the-job", "MLVAPP_TEST_LABEL", "both", True))
        for label, name, calls, refused in cases:
            with self.subTest(label=label):
                self.agent = self.tmp / f"agent-scrub-override-{label}"
                (self.agent / "cache").mkdir(parents=True)
                (self.tmp / "stand-in-app" / "app-args.json").unlink(missing_ok=True)
                probe = self.tmp / f"scrub-override-{label}-env.txt"
                ran, pub, _part, _sha, args_file, _marker = self.run_stand_in_capture(f"scrub-override-{label}", more_edits=(self.guard_swap(param_line, rule(name, calls)),),
                                                                                      env_probe=probe, inherited_env={name: "ambient-sentinel"})
                captured = pub / "capture-stdout.txt"
                said = captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"
                if refused:
                    self.assertEqual(ran.returncode, 44, f"{label}: an inherited name the job does not set was not judged: " + ran.stdout + ran.stderr + said)
                    self.assertIn(f"CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env={name} reason=inherited-value)", said)
                    self.assertFalse(args_file.exists(), f"{label}: the app was launched")
                else:
                    self.assertEqual(ran.returncode, 0, f"adversary r16 A2 on cf62b0fa ({label}): the job refused a request the capture accepts, judging an "
                                     "inherited value the capture replaces before its guard: " + ran.stdout + ran.stderr + said)
                    self.assertNotEqual(self.probed_env(probe).get(name), "ambient-sentinel", f"{label}: the inherited value reached the app")

    def run_guard_case(self, label: str, anchor: str, replacement: str, inherited: dict[str, str]) -> tuple[subprocess.CompletedProcess, str, Path, Path]:
        """One off job end to end whose bundled gate has `anchor` replaced, with `inherited` in the venue's environment, on a fresh agent root; returns (ran,
        the capture's stdout as the job published it, the published folder, the app's argv file)."""
        self.agent = self.tmp / f"agent-guard-{label}"
        (self.agent / "cache").mkdir(parents=True)
        (self.tmp / "stand-in-app" / "app-args.json").unlink(missing_ok=True)
        ran, pub, _part, _sha, args_file, _marker = self.run_stand_in_capture(f"guard-{label}", more_edits=(self.guard_swap(anchor, replacement),), inherited_env=inherited)
        captured = pub / "capture-stdout.txt"
        return ran, (captured.read_text(encoding="utf-8-sig") if captured.exists() else "<no capture-stdout.txt>"), pub, args_file

    def test_nothing_the_gate_does_while_it_is_judged_reaches_the_jobs_own_state(self) -> None:
        # r17, adversary r17 pass A1 on 6a36effd, its own input and its class: the off job dot-sourced the bundled gate into its own process to judge the
        # scrubbed names, so the gate's top level and the guard's body ran in the job's scopes. `$script:StepLog = @()` (a top-level assignment the load check
        # admits: StepLog is no variable of a fresh runspace) replaced the job's step log, and the refusal of an inherited MLVAPP_PLAY_PACE_MODE=cpu then threw
        # InvalidCastFromStringToInteger instead of the typed exit 44. Siblings: a `function script:` declaration replaced a job function (Say), and an `exit`
        # in the guard's body ended the job itself, before result.json. The capture runs all of this in its own process; the job now judges in a child
        # process of its own, so each case is the capture's refusal, exit 44, with the job's own record intact.
        function_line = "function Test-GuiSmokeParentEnvironment {"
        param_line = "    param([hashtable]$Environment = $null)"
        cases = (("a1-6a36effd-script-steplog", function_line, "$script:StepLog = @()\n" + function_line, {"MLVAPP_PLAY_PACE_MODE": "cpu"}),
                 ("sibling-script-function-say", function_line, "function script:Say([string]$Message) { }\n" + function_line, {"MLVAPP_PLAY_PACE_MODE": "cpu"}),
                 ("sibling-guard-body-exit", param_line,
                  param_line + "\n    if ($null -ne [System.Environment]::GetEnvironmentVariable('MLVAPP_TEST_LABEL')) { exit 44 }", {"MLVAPP_TEST_LABEL": "busy"}))
        for label, anchor, replacement, inherited in cases:
            with self.subTest(label=label):
                ran, said, pub, args_file = self.run_guard_case(label, anchor, replacement, inherited)
                self.assertEqual(ran.returncode, 44, f"{label}: the capture's refusal did not reach the job's exit code: " + ran.stdout + ran.stderr + said)
                self.assertNotIn("InvalidCast", ran.stdout + ran.stderr, f"adversary r17 A1 on 6a36effd ({label}): the gate replaced the job's state")
                self.assertIn("RESULT=REFERENCE_FRAME_CAPTURE_FAILED EXIT=44", ran.stdout, f"{label}: the typed result was lost: " + ran.stdout + ran.stderr)
                self.assertIn("step capture start", ran.stdout, f"{label}: a job function was replaced by the gate: " + ran.stdout)
                result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
                self.assertEqual(result["steps"].get("capture"), 44, f"{label}: result.json does not record the capture's refusal: {result}")
                self.assertFalse(args_file.exists(), f"{label}: the app was launched")
                if "pace" in json.dumps(inherited).lower():
                    self.assertIn("CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env=MLVAPP_PLAY_PACE_MODE", said)

    def test_the_judgement_starts_from_the_environment_the_capture_sets_before_its_guard(self) -> None:
        # r17, adversary r17 pass A1 on d03cff86, its own inputs: the capture sets MLVAPP_PLAYBACK_PHASE3_UNATTENDED, MLVAPP_PLAYBACK_SMOKE_TELEMETRY and
        # MLVAPP_INTERACTIVE_TRACE to '1' and MLVAPP_CRASH_FORENSICS_LOG_DIR to its -OutDir before its guard calls (capture-reference-frame.ps1:103-112), and the
        # judging child set only -ExtraEnv. A guard that refuses an inherited telemetry '0' refused (44) a request the capture accepts; a guard that refuses a
        # label only while telemetry is '1' accepted a request the capture refuses. Both directions, and a control the capture accepts.
        param_line = "    param([hashtable]$Environment = $null)"

        def no_argument_rule(condition: str) -> str:
            return (param_line + f"\n    if ($null -eq $Environment -and {condition}) {{ return [pscustomobject]@{{ verdict = 'PASS_THROUGH_REFUSED'; "
                    "message = 'PASS_THROUGH_REFUSED (env=MLVAPP_PLAYBACK_SMOKE_TELEMETRY reason=capture-state)' } }")
        cases = (("a1-d03cff86-inherited-telemetry-zero", "$env:MLVAPP_PLAYBACK_SMOKE_TELEMETRY -ceq '0'", {"MLVAPP_PLAYBACK_SMOKE_TELEMETRY": "0"}, False),
                 ("a1-d03cff86-reverse-label-while-telemetry-on", "$env:MLVAPP_TEST_LABEL -ceq 'check' -and $env:MLVAPP_PLAYBACK_SMOKE_TELEMETRY -ceq '1'",
                  {"MLVAPP_TEST_LABEL": "check"}, True),
                 ("log-dir-is-the-capture-folder", "-not ([string]$env:MLVAPP_CRASH_FORENSICS_LOG_DIR).EndsWith('capture')", {"MLVAPP_TEST_LABEL": "x"}, False),
                 ("control-label-other-value", "$env:MLVAPP_TEST_LABEL -ceq 'check' -and $env:MLVAPP_PLAYBACK_SMOKE_TELEMETRY -ceq '1'", {"MLVAPP_TEST_LABEL": "idle"}, False))
        for label, condition, inherited, refused in cases:
            with self.subTest(label=label):
                ran, said, _pub, args_file = self.run_guard_case(label, param_line, no_argument_rule(condition), inherited)
                if refused:
                    self.assertEqual(ran.returncode, 44, f"adversary r17 A1 on d03cff86 ({label}): the job accepted a request the capture refuses: " + ran.stdout + ran.stderr + said)
                    self.assertIn("CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env=MLVAPP_PLAYBACK_SMOKE_TELEMETRY reason=capture-state)", said)
                    self.assertFalse(args_file.exists(), f"{label}: the app was launched")
                else:
                    self.assertEqual(ran.returncode, 0, f"adversary r17 A1 on d03cff86 ({label}): the job refused a request the capture accepts: " + ran.stdout + ran.stderr + said)

    def test_the_off_capture_scrubs_inside_itself_right_after_its_guard(self) -> None:
        # r18 (adversary r17 pass A1 on 204ef128, and the d03cff86-A1 residual; r18 pass A1, A2 on 9bf0733a): the r17 judging child MIRRORED the capture's
        # preamble, so whatever else the capture had in scope at its guard was missing there; a child running the capture's prefix then ran its side effects
        # twice and turned its pre-guard exits into 227. The capture now runs once, inheriting the names, and scrubs them in its own process under line
        # breakpoints on every line from the first top-level statement after the one holding its guard calls to the script's last line; a Start-Process
        # command breakpoint refuses a launch before the scrub. The baked lines are the committed capture's own, read here from its AST the same way; no
        # judging child and no mirrored preamble is left. r19 (r19 pass A1, A2, A3 on d83e92e5): the guard statement's own lines are baked too (they hand
        # the guard the inherited values), and no static list of names the capture writes is kept: what the capture wrote is seen, not guessed.
        capture_path = ROOT / "tools" / "profiling" / "capture-reference-frame.ps1"
        command = ("$ast = [System.Management.Automation.Language.Parser]::ParseFile(" + _q(str(capture_path)) + ", [ref]$null, [ref]$null); "
                   "$s = @($ast.EndBlock.Statements); for ($i = 0; $i -lt $s.Count; $i++) { "
                   "if ($s[$i].Extent.Text -match 'Test-GuiSmokeParentEnvironment') { Write-Output ('LINES ' + $s[$i].Extent.StartLineNumber + ' ' + $s[$i].Extent.EndLineNumber + ' ' + "
                   "$s[$i + 1].Extent.StartLineNumber + ' ' + $ast.Extent.EndLineNumber); break } }")
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", command])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        guard_first, guard_last, first, last = (int(v) for v in next(line for line in proc.stdout.splitlines() if line.startswith("LINES ")).split()[1:5])
        lines = capture_path.read_text(encoding="utf-8").splitlines()
        self.assertTrue(lines[first - 1].startswith("$capturedLength = "), "the first stop line is not the statement after the guard")
        self.assertTrue(lines[guard_first - 1].startswith("foreach ($envGate in "), "the first guard line is not the guard statement")
        block = GeneratorTests.capture_block(self.emitted())
        self.assertIn(f"-Line ({guard_first}..{guard_last})", block, "the inherited values are not handed back on the committed capture's guard statement")
        self.assertIn(f"-Line ({first}..{last})", block, "the judging child does not stop at the committed capture's first statement after its guard")
        self.assertIn("Set-PSBreakpoint -Script ''' + $bundleCapture.Replace(\"'\", \"''\") + '''", block)
        self.assertIn("Set-PSBreakpoint -Command Start-Process", block)
        self.assertIn("' + $captureCommand)", block, "the scrub does not wrap the job's own capture command")
        self.assertIn("$scrubKeep = @('MLVAPP_HUB_PLAYBACK_CI_FIXTURE', 'MLVAPP_GPU_PLAYBACK_RECON', 'MLVAPP_GPU_EXPORT')\n", block)
        for gone in ("$env:MLVAPP_PLAYBACK_PHASE3_UNATTENDED", "$scrubGuardPath", "'$ExtraEnv = @{ '", "$judgeCommand", "$captureRefusal", "$scrubbedNames",
                     "'MLVAPP_RUN_NONCE'", "__CAPTURE_"):
            self.assertNotIn(gone, block, f"the off job still judges apart from the capture, or keeps a guessed name ({gone})")
        self.assertNotIn("Get-ReferenceFrameCaptureEnvWrites", GENERATOR.read_text(encoding="utf-8"), "the static write scan is still in the generator")

    def test_the_judgement_runs_in_the_captures_own_script_scope(self) -> None:
        # r18, adversary r17 pass A1 on 204ef128, its own input and its class: the capture binds [int]$Seconds = 30 (and its other parameters, and its
        # pre-gate variables such as $applied) before it dot-sources the gate, so a guard that reads one of them decides on the capture's value. The r17
        # judging child had the capture's environment but not its script scope, so a guard refusing the no-argument call when $Seconds -ne 30 refused (44)
        # an inherited MLVAPP_TEST_LABEL=sample the capture accepts. Both directions, siblings over other bound names, and a control whose guard reads a name
        # neither scope binds (refused in both).
        param_line = "    param([hashtable]$Environment = $null)"

        def scope_rule(condition: str) -> str:
            return (param_line + f"\n    if ($null -eq $Environment -and $env:MLVAPP_TEST_LABEL -ceq 'sample' -and ({condition})) {{ return [pscustomobject]@{{ "
                    "verdict = 'PASS_THROUGH_REFUSED'; message = 'PASS_THROUGH_REFUSED (env=MLVAPP_TEST_LABEL reason=capture-scope)' } }")
        cases = (("a1-204ef128-seconds-not-thirty", "$Seconds -ne 30", False),
                 ("reverse-seconds-thirty", "$Seconds -eq 30", True),
                 ("sibling-clip-unbound", "$null -eq $Clip", False),
                 ("sibling-pre-gate-applied-empty", "@($applied).Count -eq 0", False),
                 ("reverse-pre-gate-applied-holds-the-telemetry-name", "@($applied) -contains 'MLVAPP_PLAYBACK_SMOKE_TELEMETRY'", True),
                 ("control-a-name-neither-scope-binds", "$null -eq $NoSuchCaptureVariableAnywhere", True))
        for label, condition, refused in cases:
            with self.subTest(label=label):
                ran, said, _pub, args_file = self.run_guard_case(f"scope-{label}", param_line, scope_rule(condition), {"MLVAPP_TEST_LABEL": "sample"})
                if refused:
                    self.assertEqual(ran.returncode, 44, f"{label}: the job accepted a request the capture refuses: " + ran.stdout + ran.stderr + said)
                    self.assertIn("CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env=MLVAPP_TEST_LABEL reason=capture-scope)", said)
                    self.assertFalse(args_file.exists(), f"{label}: the app was launched")
                else:
                    self.assertEqual(ran.returncode, 0, f"adversary r17 A1 on 204ef128 ({label}): the job refused a request the capture accepts, judging the "
                                     "guard outside the capture's script scope: " + ran.stdout + ran.stderr + said)
                    self.assertTrue(args_file.exists(), f"{label}: the capture did not launch the app")

    def test_the_guards_table_call_is_handed_the_table_the_capture_hands_it(self) -> None:
        # r17, adversary r17 pass A2 on 6a36effd, its own input: the capture's -Environment call is handed its -ExtraEnv table (the profile's quality mode and
        # the two recon switches), never the inherited names. The off job handed its scrub table, so a guard that refuses MLVAPP_TEST_LABEL only when its
        # non-null table holds it refused (44) an inherited MLVAPP_TEST_LABEL=sample the capture accepts. Control: a guard that refuses a name the -ExtraEnv
        # table does hold (MLVAPP_GPU_EXPORT) refuses in both, so the table call is still made, with the capture's table.
        param_line = "    param([hashtable]$Environment = $null)"

        def table_rule(name: str) -> str:
            return (param_line + f"\n    if ($null -ne $Environment -and $Environment.ContainsKey('{name}')) {{ return [pscustomobject]@{{ verdict = 'PASS_THROUGH_REFUSED'; "
                    f"message = 'PASS_THROUGH_REFUSED (env={name} reason=table-holds-it)' }} }}")
        for label, name, refused in (("a2-6a36effd-inherited-label", "MLVAPP_TEST_LABEL", False), ("control-extra-env-name", "MLVAPP_GPU_EXPORT", True)):
            with self.subTest(label=label):
                ran, said, _pub, args_file = self.run_guard_case(label, param_line, table_rule(name), {"MLVAPP_TEST_LABEL": "sample"})
                if refused:
                    self.assertEqual(ran.returncode, 44, f"{label}: the table call was not made with the capture's table: " + ran.stdout + ran.stderr + said)
                    self.assertIn(f"CAPTURE: REFUSED - PASS_THROUGH_REFUSED (env={name} reason=table-holds-it)", said)
                    self.assertFalse(args_file.exists(), f"{label}: the app was launched")
                else:
                    self.assertEqual(ran.returncode, 0, f"adversary r17 A2 on 6a36effd ({label}): the job refused a request the capture accepts, handing the guard "
                                     "a table the capture never hands it: " + ran.stdout + ran.stderr + said)

    def test_every_value_the_job_records_reaches_the_capture_whatever_the_capture_scripts_defaults(self) -> None:
        # adversary A2 on cc0944cb, its own inputs: the job OMITTED -DisableLookAssist when the profile said false and -PresentedFrames when it was -1 (auto), so a
        # capture script's default ([switch]$DisableLookAssist = $true, [int]$PresentedFrames = 0) decided what the app ran while result.json recorded the job's
        # value. Every value the job records is now passed explicitly.
        cases = (("look-assist-false", ("$DisableLookAssist = $true", "$DisableLookAssist = $false"), ("[switch]$DisableLookAssist,", "[switch]$DisableLookAssist = $true,"),
                  lambda argv: "--no-look-assist" not in argv),
                 ("presented-frames-auto", None, ("[int]$PresentedFrames = -1,", "[int]$PresentedFrames = 0,"),
                  lambda argv: "--presented-frames" in argv and argv[argv.index("--presented-frames") + 1] != "0"))
        for label, job_edit, capture_edit, holds in cases:
            with self.subTest(label=label):
                self.agent = self.tmp / f"agent-a2-{label}"
                (self.agent / "cache").mkdir(parents=True)
                edits = (self.capture_swap(*capture_edit),) + ((job_edit,) if job_edit else ())
                ran, pub, _part, _sha, args_file, _marker = self.run_stand_in_capture(f"a2-{label}", more_edits=edits)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                argv = json.loads(args_file.read_text(encoding="utf-8"))
                self.assertTrue(holds(argv), f"the app ran a configuration other than the one the job records: {argv}")

    def test_a_failed_capture_keeps_its_code_when_the_caller_turns_native_exit_codes_into_errors(self) -> None:
        # adversary A4 on cc0944cb (the emitted job is a sibling of the generator): with $PSNativeCommandUseErrorActionPreference = $true in the session that runs
        # the job, the capture's non-zero exit threw before the job read it. The job pins the preference off, so the capture's own code is still the job's exit.
        data = b"synthetic-footage-0123456789"
        ran, _ = self.run_with_synthetic_part("nativepref", data=data, declared_length=len(data), declared_sha=hashlib.sha256(data).hexdigest())
        self.assertEqual(ran.returncode, 42, ran.stdout + ran.stderr)
        job = self.tmp / "nativepref.job.ps1"
        shutil.rmtree(self.agent / "outbox", ignore_errors=True)
        shutil.rmtree(self.agent / "work", ignore_errors=True)
        command = f"$PSNativeCommandUseErrorActionPreference = $true; $ErrorActionPreference = 'Stop'; & {_q(str(job))}; exit $LASTEXITCODE"
        ran = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command])
        self.assertEqual(ran.returncode, 42, ran.stdout + ran.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_CAPTURE_FAILED EXIT=42 CAPTURE_EXIT=42", ran.stdout)

    # --- r4 (CoS 81b6c553 P2): the emitted job itself refuses a receipt profile, before anything is written or launched ---------------------------
    def test_an_emitted_job_carrying_a_receipt_profile_refuses_before_anything_is_written_or_launched(self) -> None:
        out = self.job_for_this_agent(self.stage_build(), "receiptjob")
        job, count = re.subn(r"(?m)^\$PlaybackProcessing = '[a-z]*'$", "$PlaybackProcessing = 'receipt'", out.read_text(encoding="utf-8"))
        self.assertEqual(count, 1)
        out.write_text(job, encoding="utf-8")
        for args in ((), ("-VerifyOnly",)):
            ran = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(out), *args])
            self.assertEqual(ran.returncode, 226, ran.stdout + ran.stderr)
            self.assertIn("RESULT=REFERENCE_FRAME_FAILED STEP=receiptProfile EXIT=226", ran.stdout)
            self.assertIn("RECEIPT_PROFILE_UNSUPPORTED", ran.stdout)
            self.assertNotIn("step capture start", ran.stdout)
            self.assertFalse((self.agent / "work").exists(), "the job created its work tree before refusing")
            self.assertFalse((self.agent / "outbox").exists(), "the job created its outbox before refusing")

    # --- r4 i2: a failure between the neutral view and the capture still closes the owner-footage workspace -----------------------------------------
    def assert_window_failure_closed_the_workspace(self, ran: subprocess.CompletedProcess, part: Path, data: bytes, step: str, code: int) -> None:
        self.assertEqual(ran.returncode, code, ran.stdout + ran.stderr)
        self.assertIn(f"RESULT=REFERENCE_FRAME_FAILED STEP={step} EXIT={code}", ran.stdout)
        self.assertNotIn(part.name, ran.stdout + ran.stderr, "a footage path reached the output")
        work = next((self.agent / "work").glob("reference-frame-*"))
        self.assertEqual([p.name for p in (work / "owner-clip").iterdir()], [], "a neutral view outlived a failure in the cleanup window")
        self.assertEqual(part.read_bytes(), data, "the original part changed")
        self.assertFalse((self.artifacts() / "capture-stdout.txt").exists(), "the capture was launched")
        result = json.loads((self.artifacts() / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["failedStep"], result["exitCode"]), (step, code))

    def test_the_workspace_is_closed_after_the_view_is_built_on_a_bundle_hash_read_failure(self) -> None:
        data = b"synthetic-footage-0123456789"
        ran, part = self.run_with_synthetic_part("winhash", data=data, declared_length=len(data), declared_sha=hashlib.sha256(data).hexdigest(),
                                                 edit=("Get-ShaLower (Join-Path $BundleDir $entry.name)", "Get-ShaLower (Join-Path $BundleDir 'injected-absent-bundle-file')"))
        self.assert_window_failure_closed_the_workspace(ran, part, data, "bundleReverify", 219)

    def test_the_workspace_is_closed_after_the_view_is_built_on_a_capture_dir_create_failure(self) -> None:
        data = b"synthetic-footage-0123456789"
        ran, part = self.run_with_synthetic_part("windir", data=data, declared_length=len(data), declared_sha=hashlib.sha256(data).hexdigest(),
                                                 edit=("[void](New-AttrCudaDirectory -Path $captureOut)", "throw 'INJECTED_CAPTURE_DIR_FAILURE'"))
        self.assert_window_failure_closed_the_workspace(ran, part, data, "captureSetup", 227)

    # --- r4 i3: exit 225 invalidates the candidate manifest as well as result.json -----------------------------------------------------------------
    def test_a_view_that_changed_during_the_capture_marks_the_candidate_manifest_invalid(self) -> None:
        ran, pub, _, _, _, _ = self.run_stand_in_capture("viewchanged", edit=(
            "Assert-AttrCudaOwnerFootageViewsIntact -Views @($ownerViews); $viewsIntactAfterCapture = $true",
            "throw 'INJECTED_VIEW_CHANGED'; $viewsIntactAfterCapture = $true"))
        self.assertEqual(ran.returncode, 225, ran.stdout + ran.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_FAILED STEP=footageViewIntact EXIT=225", ran.stdout)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["status"], result["exitCode"], result["captureExitCode"]), ("capture-failed", 225, 0))
        self.assertIsNone(result["candidateSha256"])
        candidate = json.loads((pub / "capture" / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertNotEqual(candidate["status"], "candidate-unreviewed", "the candidate still describes itself as a candidate")
        self.assertEqual(candidate["status"], "invalid")
        self.assertIs(candidate["invalid"], True)
        self.assertIn("OWNER_FOOTAGE_VIEW_CHANGED_DURING_CAPTURE", candidate["invalid_reasons"])
        self.assertIs(result["candidateInvalidated"], True)
        self.assertIs(result["candidateInvalidMarker"], True, "the marker is written whenever a manifest is invalidated, not only when the stamp fails")

    # --- VENUE-REFERENCE-FRAME-CANDIDATE-INVALID-MARKER-1: the in-place stamp is best effort, so a durable marker backs it -------------------------
    VIEW_CHANGED = ("Assert-AttrCudaOwnerFootageViewsIntact -Views @($ownerViews); $viewsIntactAfterCapture = $true",
                    "throw 'INJECTED_VIEW_CHANGED'; $viewsIntactAfterCapture = $true")
    # (a) the manifest on disk does not parse when the job comes to stamp it
    UNPARSEABLE_MANIFEST = ("$candidatePath = Join-Path $captureOut 'reference-frame-candidate.json'",
                            "$candidatePath = Join-Path $captureOut 'reference-frame-candidate.json'; "
                            "[IO.File]::WriteAllText($candidatePath, '{\"status\": \"candidate-unreviewed\", \"truncated')")
    # (b) the manifest parses, but publishing the stamped copy fails
    STAMP_PUBLISH_FAILS = ("[void](Publish-AttrCudaText -Path $candidatePath -Value ($candidateDoc | ConvertTo-Json -Depth 64))",
                           "throw 'INJECTED_CANDIDATE_PUBLISH_FAILURE'")
    # (c) the marker cannot be written either
    MARKER_PUBLISH_FAILS = ("[void](Publish-AttrCudaText -Path $candidateMarkerPath ",
                            "throw 'INJECTED_MARKER_PUBLISH_FAILURE'; [void](Publish-AttrCudaText -Path $candidateMarkerPath ")

    @staticmethod
    def _frame_provenance():
        import importlib.util
        spec = importlib.util.spec_from_file_location("frame_provenance_under_test", ROOT / "tools" / "profiling" / "frame_provenance.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module

    def assert_failed_stamp_left_a_marker_and_no_candidate(self, ran: subprocess.CompletedProcess, pub: Path) -> dict:
        self.assertEqual(ran.returncode, 225, ran.stdout + ran.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_FAILED STEP=footageViewIntact EXIT=225", ran.stdout)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["status"], result["exitCode"], result["captureExitCode"]), ("capture-failed", 225, 0))
        self.assertIsNone(result["candidateSha256"])
        self.assertIs(result["candidateInvalidated"], False, "the stamp did not land: result.json must not say it did")
        marker = pub / "capture" / "reference-frame-candidate.invalid"
        self.assertTrue(marker.is_file(), "no durable invalid marker: the manifest still reads as a candidate")
        document = json.loads(marker.read_text(encoding="utf-8-sig"))
        self.assertIs(document["invalid"], True)
        self.assertIn("OWNER_FOOTAGE_VIEW_CHANGED_DURING_CAPTURE", document["invalid_reasons"])
        self.assertIs(result["candidateInvalidMarker"], True)
        # the reader in tree honours it: marker present = not a candidate, whatever the manifest says
        self.assertEqual(self._frame_provenance().index_capture_records(str(pub)), {}, "frame_provenance still indexes the capture as a candidate")
        return result

    def test_a_manifest_that_does_not_parse_leaves_a_marker_even_so(self) -> None:
        ran, pub, _, _, _, _ = self.run_stand_in_capture("unparseable", edit=self.VIEW_CHANGED, more_edits=(self.UNPARSEABLE_MANIFEST,))
        self.assertIn("CANDIDATE_NOT_INVALIDATED", ran.stdout)
        self.assert_failed_stamp_left_a_marker_and_no_candidate(ran, pub)
        with self.assertRaises(ValueError):
            json.loads((pub / "capture" / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))

    def test_a_stamp_that_cannot_be_published_leaves_a_marker_anyway(self) -> None:
        ran, pub, _, _, _, _ = self.run_stand_in_capture("stampfails", edit=self.VIEW_CHANGED, more_edits=(self.STAMP_PUBLISH_FAILS,))
        self.assertIn("CANDIDATE_NOT_INVALIDATED", ran.stdout)
        self.assert_failed_stamp_left_a_marker_and_no_candidate(ran, pub)
        # the manifest kept its old, unstamped text: this is exactly the case the marker exists for
        manifest = json.loads((pub / "capture" / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(manifest["status"], "candidate-unreviewed")

    def test_when_neither_the_stamp_nor_the_marker_can_be_written_the_manifest_is_moved_out_of_the_candidate_name(self) -> None:
        ran, pub, _, _, _, _ = self.run_stand_in_capture("nomarker", edit=self.VIEW_CHANGED,
                                                         more_edits=(self.STAMP_PUBLISH_FAILS, self.MARKER_PUBLISH_FAILS))
        self.assertEqual(ran.returncode, 225, ran.stdout + ran.stderr)
        self.assertIn("CANDIDATE_MARKER_NOT_WRITTEN", ran.stdout)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["status"], result["exitCode"], result["captureExitCode"]), ("capture-failed", 225, 0))
        self.assertIsNone(result["candidateSha256"])
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"], result["candidateQuarantined"]), (False, False, True))
        self.assertFalse((pub / "capture" / "reference-frame-candidate.json").exists(), "the manifest still carries the candidate name")
        self.assertFalse((pub / "capture" / "reference-frame-candidate.invalid").exists())
        self.assertEqual(self._frame_provenance().index_capture_records(str(pub)), {})

    # REFERENCE-FRAME-QUARANTINE-NUMBERED-TARGET-1: defense-in-depth, not the ordinary same-jobId rerun (that recreates the outbox fresh, so the
    # fixture plants the earlier quarantine by hand). The numbering is Set-GuiSmokeReceiptInvalid's (<stem>.INVALID<ext>, then
    # <stem>.INVALID.<n><ext>); nothing is overwritten and the move does not throw.
    @staticmethod
    def occupied_quarantine_target(*names: str) -> tuple[str, str]:
        writes = "; ".join(f"[IO.File]::WriteAllText((Join-Path $captureOut '{name}'), 'earlier-run-{name}')" for name in names)
        anchor = "$candidatePath = Join-Path $captureOut 'reference-frame-candidate.json'"
        return (anchor, f"{anchor}; {writes}")

    def assert_quarantined_to(self, ran: subprocess.CompletedProcess, pub: Path, target: str, kept: tuple[str, ...]) -> None:
        self.assertEqual(ran.returncode, 225, ran.stdout + ran.stderr)
        self.assertNotIn("CANDIDATE_NOT_QUARANTINED", ran.stdout, "the quarantine rename threw on an occupied target")
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"], result["candidateQuarantined"]), (False, False, True))
        capture = pub / "capture"
        self.assertFalse((capture / "reference-frame-candidate.json").exists(), "the manifest still carries the candidate name")
        self.assertIn("candidate-unreviewed", (capture / target).read_text(encoding="utf-8-sig"), "the manifest is not at the numbered target")
        for name in kept:
            self.assertEqual((capture / name).read_text(encoding="utf-8-sig"), f"earlier-run-{name}", f"{name} was overwritten")
        self.assertEqual(self._frame_provenance().index_capture_records(str(pub)), {})

    def test_an_occupied_quarantine_target_is_numbered_not_overwritten_and_the_manifest_still_leaves_the_candidate_name(self) -> None:
        ran, pub, _, _, _, _ = self.run_stand_in_capture("quarantineoccupied", edit=self.VIEW_CHANGED, more_edits=(
            self.STAMP_PUBLISH_FAILS, self.MARKER_PUBLISH_FAILS, self.occupied_quarantine_target("reference-frame-candidate.INVALID.json")))
        self.assert_quarantined_to(ran, pub, "reference-frame-candidate.INVALID.1.json", ("reference-frame-candidate.INVALID.json",))

    def test_a_second_occupied_quarantine_target_numbers_past_the_first(self) -> None:
        ran, pub, _, _, _, _ = self.run_stand_in_capture("quarantineoccupied2", edit=self.VIEW_CHANGED, more_edits=(
            self.STAMP_PUBLISH_FAILS, self.MARKER_PUBLISH_FAILS,
            self.occupied_quarantine_target("reference-frame-candidate.INVALID.json", "reference-frame-candidate.INVALID.1.json")))
        self.assert_quarantined_to(ran, pub, "reference-frame-candidate.INVALID.2.json",
                                   ("reference-frame-candidate.INVALID.json", "reference-frame-candidate.INVALID.1.json"))

    # REFERENCE-FRAME-QUARANTINE-FOLLOWUPS-1: the quarantine is best effort too. When the move itself throws, the job still exits 225 and says so:
    # CANDIDATE_NOT_QUARANTINED is printed, result.json carries candidateQuarantined=false, and the manifest is left exactly as the capture wrote it.
    def test_a_quarantine_rename_that_throws_is_reported_and_leaves_the_candidate_unchanged(self) -> None:
        before = self.tmp / "candidate-before-quarantine.json"
        move = "Move-Item -LiteralPath $candidatePath -Destination $quarantineTarget -ErrorAction Stop"
        failing_move = (move, f"[IO.File]::Copy($candidatePath, '{str(before).replace(chr(39), chr(39) * 2)}'); throw 'INJECTED_QUARANTINE_RENAME_FAILURE'")
        ran, pub, _, _, _, _ = self.run_stand_in_capture("quarantinemovefails", edit=self.VIEW_CHANGED, more_edits=(
            self.STAMP_PUBLISH_FAILS, self.MARKER_PUBLISH_FAILS, failing_move))
        self.assertEqual(ran.returncode, 225, ran.stdout + ran.stderr)
        self.assertIn("RESULT=REFERENCE_FRAME_FAILED STEP=footageViewIntact EXIT=225", ran.stdout)
        self.assertIn("CANDIDATE_NOT_QUARANTINED", ran.stdout, "the swallowed rename failure left no diagnostic")
        self.assertIn("INJECTED_QUARANTINE_RENAME_FAILURE", ran.stdout, "the diagnostic does not carry the rename's error")
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["status"], result["exitCode"], result["captureExitCode"]), ("capture-failed", 225, 0))
        self.assertIsNone(result["candidateSha256"])
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"], result["candidateQuarantined"]), (False, False, False))
        capture = pub / "capture"
        self.assertTrue(before.is_file(), "the injected failure did not run: this fixture is stale")
        self.assertEqual((capture / "reference-frame-candidate.json").read_bytes(), before.read_bytes(), "the candidate manifest changed")
        self.assertEqual(sorted(p.name for p in capture.glob("*INVALID*")), [], "a quarantine target or marker was written")

    def test_a_marker_that_cannot_be_written_but_a_stamp_that_lands_is_still_not_a_candidate_to_the_reader(self) -> None:
        """REFERENCE-FRAME-CONSUMER-HONORS-INVALID-STAMP-1: marker publish fails, stamp succeeds -> no marker and no quarantine (the job only does
        either when the stamp failed too), so the stamp alone must keep frame_provenance from indexing the voided capture."""
        ran, pub, _, _, _, _ = self.run_stand_in_capture("markerfails", edit=self.VIEW_CHANGED, more_edits=(self.MARKER_PUBLISH_FAILS,))
        self.assertEqual(ran.returncode, 225, ran.stdout + ran.stderr)
        self.assertIn("CANDIDATE_MARKER_NOT_WRITTEN", ran.stdout)
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"], result["candidateQuarantined"]), (True, False, None))
        self.assertFalse((pub / "capture" / "reference-frame-candidate.invalid").exists())
        manifest = json.loads((pub / "capture" / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((manifest["status"], manifest["invalid"]), ("invalid", True))
        # No `skipped` argument first, so a reader that predates the stamp check fails here on the assertion, not on a TypeError for the new parameter.
        self.assertEqual(self._frame_provenance().index_capture_records(str(pub)), {}, "frame_provenance still indexes the stamped-invalid capture")
        skipped: list[dict] = []
        self.assertEqual(self._frame_provenance().index_capture_records(str(pub), skipped), {}, "frame_provenance still indexes the stamped-invalid capture")
        self.assertEqual([s["reason"] for s in skipped], ["manifest-stamped-invalid"])

    def test_a_capture_that_passed_writes_no_invalid_marker_and_reports_none(self) -> None:
        ran, pub, _, _, _, _ = self.run_stand_in_capture("nomarkerok")
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertFalse((pub / "capture" / "reference-frame-candidate.invalid").exists())
        result = json.loads((pub / "result.json").read_text(encoding="utf-8-sig"))
        self.assertEqual((result["candidateInvalidated"], result["candidateInvalidMarker"], result["candidateQuarantined"]), (None, None, None))
        self.assertEqual(len(self._frame_provenance().index_capture_records(str(pub))), 1)

    def test_the_comment_states_the_marker_rule_and_no_longer_claims_the_manifest_alone_decides(self) -> None:
        text = GENERATOR.read_text(encoding="utf-8")
        self.assertNotIn("so the manifest alone never\n# reads as a candidate", text)
        self.assertIn("reference-frame-candidate.invalid", text)
        self.assertIn("marker present = not a candidate", text)

    # REFERENCE-FRAME-JOB-HEADER-CLAIM-QUALIFY-1: the same claim, in the header comment (unwrapped) and in the doc, is qualified the way the body is.
    UNCONDITIONAL_CLAIM = re.compile(r"manifest\s+alone\s+never\s+reads\s+as\s+a\s+candidate", re.IGNORECASE)

    def test_no_comment_claims_the_stamped_manifest_alone_never_reads_as_a_candidate_wrapped_or_not(self) -> None:
        text = GENERATOR.read_text(encoding="utf-8")
        self.assertIsNone(self.UNCONDITIONAL_CLAIM.search(re.sub(r"\s*\n#\s*", " ", text)), "an unconditional 'the manifest alone never reads as a candidate' survives")
        self.assertIsNone(self.UNCONDITIONAL_CLAIM.search(text))
        header = text.split("# NOT COVERED HERE", 1)[0]
        self.assertIn("best effort", header, "the header does not say the in-place stamp is best effort")
        self.assertIn("reference-frame-candidate.invalid", header, "the header does not name the marker that backs the stamp")
        doc = (ROOT / "docs" / "playback-clip-length-rule.md").read_text(encoding="utf-8")
        row = next(line for line in doc.splitlines() if "bachelor/reference-frame-runner-job.ps1" in line and "VENUE-REFERENCE-FRAME-JOB-1" in line)
        self.assertIsNone(self.UNCONDITIONAL_CLAIM.search(row))
        self.assertIn("best effort", row, "the doc row presents the in-place stamp as unconditional")
        self.assertIn("moved out of the candidate name", row, "the doc row omits the last-resort quarantine")


@requires_pwsh
class CaptureScriptGateProfileArgumentTests(oracle_tests._LauncherCase):
    """capture-reference-frame.ps1 against a fake app that records its argv and writes a chosen receipt."""

    def run_capture(self, line: str | None, *extra: str, nonce_mode: str = "echo", exit_code: int = 0) -> tuple[subprocess.CompletedProcess, list[str]]:
        out = self.tmp / "capture-out"
        out.mkdir(exist_ok=True)
        grab = self.tmp / "grab.template"
        grab.write_bytes(b"\0" * 65536)
        args_file = self.tmp / "app-args.json"
        if args_file.exists():
            args_file.unlink()
        fake = oracle_tests._make_fake_app(self.tmp, exit_code=exit_code, nonce_mode=nonce_mode, args_file=args_file,
                                           copies=self.log_template(line) + ((grab, str(out / "reference-frame.png")),))
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(CAPTURE),
                     "-Exe", str(fake), "-Clip", str(self.clip), "-OutDir", str(out), "-Seconds", "25", "-SettleMs", "100",
                     "-Commit", "0123456789abcdef0123456789abcdef01234567", *extra], timeout=240)
        argv = json.loads(args_file.read_text(encoding="utf-8")) if args_file.exists() else []
        return proc, argv

    def test_the_default_argv_is_today_s_argv_byte_for_byte(self) -> None:
        proc, argv = self.run_capture(oracle_tests._good_line())
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        shot = str(self.tmp / "capture-out" / "reference-frame.png")
        self.assertEqual(argv, ["--gui-smoke-playback", "--input", str(self.clip), "--scope", "none", "--no-zebras", "--seconds", "25",
                                "--settle-ms", "100", "--start-frame", "0", "--drop-frame-mode", "off",
                                "--presented-frames", "480", "--screenshot-output", shot])

    def test_the_gate_profile_arguments_reach_the_app(self) -> None:
        proc, argv = self.run_capture(oracle_tests._good_line(), "-StartFrame", "120", "-DisableLookAssist", "-PlaybackProcessing", "subset")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(argv[argv.index("--start-frame") + 1], "120")
        self.assertIn("--no-look-assist", argv)
        self.assertIn("--playback-processing=subset", argv)
        # nothing else moved: the same flags in the same order, the screenshot path still last
        self.assertEqual(argv[-2], "--screenshot-output")
        self.assertEqual(argv.count("--start-frame"), 1)

    def test_each_argument_alone_changes_only_its_own_flag(self) -> None:
        _, base = self.run_capture(oracle_tests._good_line())
        for extra, expected in ((("-DisableLookAssist",), ["--no-look-assist"]), (("-PlaybackProcessing", "receipt"), ["--playback-processing=receipt"])):
            with self.subTest(extra=extra):
                proc, argv = self.run_capture(oracle_tests._good_line(), *extra)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertEqual([a for a in argv if a not in base], expected)

    def test_the_manifest_records_the_gate_profile_it_ran_under(self) -> None:
        proc, _ = self.run_capture(oracle_tests._good_line(), "-StartFrame", "120", "-DisableLookAssist", "-PlaybackProcessing", "subset",
                                   "-ProfileId", "wb_locked")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        manifest = json.loads((self.tmp / "capture-out" / "reference-frame-candidate.json").read_text(encoding="utf-8-sig"))
        self.assertEqual(manifest["status"], "candidate-unreviewed")
        self.assertEqual(manifest["profileId"], "wb_locked")
        self.assertEqual(manifest["settings"]["startFrame"], 120)
        self.assertIs(manifest["settings"]["lookAssistDisabled"], True)
        self.assertEqual(manifest["settings"]["playbackProcessing"], "subset")

    def test_an_unknown_processing_mode_is_refused_before_any_launch(self) -> None:
        proc, argv = self.run_capture(oracle_tests._good_line(), "-PlaybackProcessing", "bogus")
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(argv, [], "the app was launched with an unknown processing mode")

    # --- the receipt check is not weakened by the new arguments ----------------------------------------------------------------------------------
    PROFILE = ("-StartFrame", "120", "-DisableLookAssist", "-PlaybackProcessing", "subset")

    def test_the_receipt_check_still_refuses_a_receipt_without_source_advanced_under_the_gate_profile(self) -> None:
        proc, _ = self.run_capture(oracle_tests._pre_enforce_3_line(), *self.PROFILE)
        self.assertEqual(proc.returncode, EXIT_INVALID, proc.stdout + proc.stderr)
        self.assertIn("CAPTURE: INVALID", proc.stdout)
        self.assertIn("INVALID_SOURCE_FRAMES", proc.stdout)
        self.assertFalse((self.tmp / "capture-out" / "reference-frame-candidate.json").exists())

    def test_the_receipt_check_still_refuses_a_receipt_with_another_runs_nonce_under_the_gate_profile(self) -> None:
        proc, _ = self.run_capture(oracle_tests._good_line(), *self.PROFILE, nonce_mode="stale")
        self.assertEqual(proc.returncode, EXIT_INVALID, proc.stdout + proc.stderr)
        self.assertIn("CAPTURE: INVALID", proc.stdout)
        self.assertFalse((self.tmp / "capture-out" / "reference-frame-candidate.json").exists())

    def test_the_receipt_check_still_refuses_a_receipt_with_no_nonce_under_the_gate_profile(self) -> None:
        proc, _ = self.run_capture(oracle_tests._good_line(), *self.PROFILE, nonce_mode="absent")
        self.assertEqual(proc.returncode, EXIT_INVALID, proc.stdout + proc.stderr)

    def test_a_run_with_no_summary_at_all_is_still_invalid_under_the_gate_profile(self) -> None:
        proc, _ = self.run_capture(None, *self.PROFILE)
        self.assertEqual(proc.returncode, EXIT_INVALID, proc.stdout + proc.stderr)

    def test_the_receipt_oracle_lines_of_the_script_are_untouched(self) -> None:
        text = CAPTURE.read_text(encoding="utf-8")
        for needle in ("-ExpectedRunNonce $runNonce", "if ($captureVerdict.invalid) {", "exit $captureVerdict.exitCode",
                       "Get-GuiSmokeEvidencePlayVerdict -Summary $captureSummary", "-KilledByLauncher $captureKilled"):
            self.assertEqual(text.count(needle), 1, needle)


M16_1243_FRAMES = 612          # 25.526 s at 23.976 fps; from -StartFrame 120 the footage left is 492 frames = 20.521 s
M16_1243_START_FRAME = "120"


@requires_pwsh
class CaptureScriptPinnedWindowTests(oracle_tests._LauncherCase):
    """REFERENCE-FRAME-PINNED-WINDOW-GATE-1: a pinned-frame capture needs the PINNED frame, not real-time pace.

    OUTPUT-BUDGET-KNOWN-GOOD-PIN-2 r1 could not capture the known-good frame of M16-1243 (wb_locked, startFrame 120, 20.521 s of footage left):
    `-Seconds 30` returned 41 CLIP_TOO_SHORT although the app only ever plays min(--seconds, N / fps) = 20.02 s of it (smokePlayRequestSeconds,
    platform/qt/PlaybackFrameRange.h), and `-Seconds 20` came back as exit 4 with the app's exit 11 reading as an untyped `exited 11 (NONE)`.
    A fake app records its argv and writes a chosen receipt; no venue, no footage, no app launch."""

    def setUp(self) -> None:
        super().setUp()
        self.clip = write_synthetic_mlv(self.tmp / ("m16" + MLV_EXTENSION), M16_1243_FRAMES)

    def run_capture(self, line: str | None, *extra: str, exit_code: int = 0, stderr_text: str = "") -> tuple[subprocess.CompletedProcess, list[str]]:
        out = self.tmp / "capture-out"
        out.mkdir(exist_ok=True)
        grab = self.tmp / "grab.template"
        grab.write_bytes(b"\0" * 65536)
        args_file = self.tmp / "app-args.json"
        if args_file.exists():
            args_file.unlink()
        fake = oracle_tests._make_fake_app(self.tmp, exit_code=exit_code, args_file=args_file, stderr_text=stderr_text,
                                           copies=self.log_template(line) + ((grab, str(out / "reference-frame.png")),))
        proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(CAPTURE),
                     "-Exe", str(fake), "-Clip", str(self.clip), "-OutDir", str(out), "-SettleMs", "100", "-StartFrame", M16_1243_START_FRAME,
                     "-Commit", "0123456789abcdef0123456789abcdef01234567", *extra], timeout=240)
        argv = json.loads(args_file.read_text(encoding="utf-8")) if args_file.exists() else []
        return proc, argv

    @staticmethod
    def pinned_line(**overrides: object) -> str:
        return oracle_tests._good_line(**{"total_frames": M16_1243_FRAMES, "clip_seconds": 25.526, "presented_frames": 480, **overrides})

    def test_a_timeout_longer_than_the_footage_left_does_not_refuse_a_pinned_frame_capture(self) -> None:
        """Failure shape 1: -Seconds 30 is a TIMEOUT for a pinned run, so it may exceed the 20.521 s left after startFrame 120."""
        proc, argv = self.run_capture(self.pinned_line(), "-Seconds", "30")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertNotIn("CLIP_TOO_SHORT", proc.stdout)
        self.assertEqual(argv[argv.index("--seconds") + 1], "30")
        self.assertEqual(argv[argv.index("--presented-frames") + 1], "480")
        self.assertEqual(argv[argv.index("--start-frame") + 1], M16_1243_START_FRAME)

    def test_the_timeout_equal_to_the_footage_left_still_passes(self) -> None:
        proc, _ = self.run_capture(self.pinned_line(), "-Seconds", "20")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_a_time_based_capture_still_refuses_a_window_longer_than_the_footage_left(self) -> None:
        """-PresentedFrames 0 plays for -Seconds of wall clock, so there the window IS -Seconds and 41 stays."""
        proc, argv = self.run_capture(self.pinned_line(), "-Seconds", "30", "-PresentedFrames", "0")
        self.assertEqual(proc.returncode, 41, proc.stdout + proc.stderr)
        self.assertIn("CLIP_TOO_SHORT", proc.stdout)
        self.assertEqual(argv, [], "the app was launched past a refused window")

    def test_a_pinned_frame_target_that_outlasts_the_footage_left_is_still_refused(self) -> None:
        """The window is min(-Seconds, N / fps): N = 600 frames is 25.02 s, more than the 20.521 s left, whatever the timeout."""
        proc, argv = self.run_capture(self.pinned_line(), "-Seconds", "30", "-PresentedFrames", "600")
        self.assertEqual(proc.returncode, 41, proc.stdout + proc.stderr)
        self.assertIn("CLIP_TOO_SHORT", proc.stdout)
        self.assertEqual(argv, [])

    def test_a_timeout_under_the_floor_is_still_refused_whatever_the_target(self) -> None:
        proc, argv = self.run_capture(self.pinned_line(), "-Seconds", "10")
        self.assertEqual(proc.returncode, 41, proc.stdout + proc.stderr)
        self.assertIn("PLAY_WINDOW_TOO_SHORT", proc.stdout)
        self.assertEqual(argv, [])

    def test_a_target_under_the_floor_is_still_refused(self) -> None:
        proc, argv = self.run_capture(self.pinned_line(), "-Seconds", "30", "-PresentedFrames", "24")
        self.assertEqual(proc.returncode, 41, proc.stdout + proc.stderr)
        self.assertIn("PLAY_WINDOW_TOO_SHORT", proc.stdout)
        self.assertEqual(argv, [])

    def test_the_receipt_oracle_still_judges_a_pinned_run_over_the_window_it_played(self) -> None:
        """Widening the gate must not widen the verdict: a receipt that wrapped, or whose engine consumed fewer than the window, stays INVALID (43)."""
        for label, line in (("wrapped", self.pinned_line(wrapped=1, wrap_count=1)),
                            ("source frames short", self.pinned_line(source_advanced=479)),
                            ("clip under the window it played", self.pinned_line(clip_seconds=19.0))):
            with self.subTest(label):
                proc, _ = self.run_capture(line, "-Seconds", "30")
                self.assertEqual(proc.returncode, EXIT_INVALID, proc.stdout + proc.stderr)
                self.assertIn("CAPTURE: INVALID", proc.stdout)
                self.assertFalse((self.tmp / "capture-out" / "reference-frame-candidate.json").exists())

    def test_a_pinned_frame_never_presented_is_a_typed_failure_not_a_candidate(self) -> None:
        """Failure shape 2, as far as the tool can see it: the app exits 11 (`exact presented-frame target was not met`) and writes no frame."""
        stderr = "[GUI-SMOKE] ERROR: exact presented-frame target was not met; target=480 observed=418."
        proc, _ = self.run_capture(None, "-Seconds", "30", exit_code=11, stderr_text=stderr)
        self.assertEqual(proc.returncode, PINNED_FRAME_NOT_PRESENTED_EXIT, proc.stdout + proc.stderr)
        self.assertIn("PINNED_FRAME_NOT_PRESENTED", proc.stdout)
        self.assertIn("target=480", proc.stdout)
        self.assertIn("observed=418", proc.stdout)
        self.assertNotIn("(NONE)", proc.stdout)
        self.assertFalse((self.tmp / "capture-out" / "reference-frame-candidate.json").exists())

    def test_any_other_app_failure_keeps_its_own_reason(self) -> None:
        proc, _ = self.run_capture(None, "-Seconds", "30", exit_code=7, stderr_text="[GUI-SMOKE] ERROR: Play action did not enter checked state.")
        self.assertEqual(proc.returncode, APP_EXITED_NONZERO_EXIT, proc.stdout + proc.stderr)
        self.assertNotIn("PINNED_FRAME_NOT_PRESENTED", proc.stdout)
        self.assertIn("exe exited 7", proc.stdout)

    def test_the_two_app_failures_exit_with_different_codes_and_neither_is_the_never_started_code(self) -> None:
        """REFERENCE-FRAME-EXIT-CODE-DISAMBIGUATE-1: executed, not read -- result.json captureExitCode tells these apart."""
        pinned, _ = self.run_capture(None, "-Seconds", "30", exit_code=11,
                                     stderr_text="[GUI-SMOKE] ERROR: exact presented-frame target was not met; target=480 observed=418.")
        other, _ = self.run_capture(None, "-Seconds", "30", exit_code=7, stderr_text="[GUI-SMOKE] ERROR: Play action did not enter checked state.")
        self.assertEqual(len({pinned.returncode, other.returncode, NEVER_STARTED_EXIT}), 3, (pinned.returncode, other.returncode))


# REFERENCE-FRAME-EXIT-CODE-DISAMBIGUATE-1: capture-reference-frame.ps1 used exit 4 for four causes. One code per cause now; 4 stays the true
# never-started case so receipts written before this card keep their meaning. All below 100 (the venue job's header: "all below 100"), and
# clear of every code the script, the gui-smoke helpers and the job already use.
NEVER_STARTED_EXIT = 4
EXIT_CODE_LOST_EXIT = 45
PINNED_FRAME_NOT_PRESENTED_EXIT = 46
APP_EXITED_NONZERO_EXIT = 47
# 3 CANNOT-DETERMINE, 5 no frame, 6 degenerate grab, 17 hub VM refused, 41 CLIP_TOO_SHORT / PLAY_WINDOW_TOO_SHORT, 42 CLIP_LENGTH_UNKNOWN,
# 43 INVALID, 44 inherited autoplay; the job's own 70 (no exit code) and 199 (fold of a code outside 1-199).
RESERVED_CAPTURE_EXITS = frozenset({0, 3, 5, 6, 17, 41, 42, 43, 44, 70, 199})


class CaptureScriptFailureCodeTests(unittest.TestCase):
    """The four causes that shared `exit 4`, read from the script's own text (no pwsh, no app)."""

    CAUSES = {
        "never-started": ("process-never-started", NEVER_STARTED_EXIT),
        "exit-code-lost": ("exit-code-lost", EXIT_CODE_LOST_EXIT),
        "pinned-frame-not-presented": ("PINNED_FRAME_NOT_PRESENTED", PINNED_FRAME_NOT_PRESENTED_EXIT),
        "app-exited-nonzero": ("exe exited", APP_EXITED_NONZERO_EXIT),
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = CAPTURE.read_text(encoding="utf-8")
        cls.header = cls.text.split("[CmdletBinding()]", 1)[0]

    def exit_after(self, token: str) -> int:
        """The first `exit N` that follows the failure line carrying `token` (a literal number, never an expression)."""
        start = self.text.find(f"CAPTURE: FAILED - {token}")
        self.assertGreaterEqual(start, 0, f"no `CAPTURE: FAILED - {token}` line in the script")
        match = re.search(r"\bexit (\d+)\b", self.text[start:])
        self.assertIsNotNone(match, token)
        return int(match.group(1))

    def test_each_failure_cause_has_a_code_of_its_own(self) -> None:
        codes = {name: self.exit_after(token) for name, (token, _) in self.CAUSES.items()}
        self.assertEqual(len(set(codes.values())), len(codes), f"two causes share a code: {codes}")

    def test_the_codes_are_the_documented_ones_and_four_stays_the_never_started_case(self) -> None:
        for name, (token, expected) in self.CAUSES.items():
            with self.subTest(name):
                self.assertEqual(self.exit_after(token), expected)

    def test_no_new_code_collides_with_a_code_the_capture_or_the_job_already_uses(self) -> None:
        for name, (_, code) in self.CAUSES.items():
            if name == "never-started":
                continue
            with self.subTest(name):
                self.assertNotIn(code, RESERVED_CAPTURE_EXITS)
                self.assertTrue(1 <= code < 100, "the venue job's header promises every capture code is below 100")
        # the reserved set is not stale: each of its script-level members is still a literal exit in the script or its gate helper
        helper = (CAPTURE.parent / "gui-smoke-length-gate.ps1").read_text(encoding="utf-8")
        for code in (3, 5, 6, 17, 44):
            self.assertRegex(self.text, rf"\bexit {code}\b")
        for code in (41, 42, 43):
            self.assertRegex(helper, rf"return {code}\b|exitCode = {code}\b")

    def test_the_header_names_every_code_beside_the_existing_ones(self) -> None:
        for name, (token, code) in self.CAUSES.items():
            with self.subTest(name):
                self.assertRegex(self.header, rf"\b{code}\b[^\n]*{re.escape(token)}|{re.escape(token)}[^\n]*\b{code}\b")
        for code in (3, 5, 6, 17, 41, 42, 43, 44):
            with self.subTest(existing=code):
                self.assertRegex(self.header, rf"\b{code}\b")

    def test_the_runner_job_still_passes_every_capture_code_through(self) -> None:
        """The job does not branch on the value, so it needs no change: the raw code is the job's exit and captureExitCode."""
        job = GENERATOR.read_text(encoding="utf-8")
        self.assertIn("$captureExitCode = $captureRc", job)
        self.assertIn("if ($captureRc -ne 0 -and ($captureRc -lt 1 -or $captureRc -gt 199)) { $captureRc = 199 }", job)
        self.assertIn("RESULT=REFERENCE_FRAME_CAPTURE_FAILED EXIT=$captureRc CAPTURE_EXIT=$captureExitCode", job)


# The generator's own functions, run in ONE pwsh process over many inputs: each named function is taken out of the generator by the PowerShell parser
# (never by text) and dot-sourced, so the test calls the code the generator runs.
_FUNCTION_HARNESS = r"""
param([string]$Generator, [string]$Functions, [string]$Call, [string]$InputPath, [string]$OutputPath)
$ErrorActionPreference = 'Stop'
$tokens = $null; $errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Generator, [ref]$tokens, [ref]$errors)
foreach ($name in $Functions.Split(',')) {
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -ceq $name }, $true)
    if ($null -eq $fn) { throw "FUNCTION_MISSING $name" }
    . ([scriptblock]::Create($fn.Extent.Text))
}
$results = [System.Collections.Generic.List[object]]::new()
foreach ($case in @([IO.File]::ReadAllText($InputPath) | ConvertFrom-Json)) {
    $bytes = [Convert]::FromBase64String([string]$case.b64)
    if ($Call -ceq 'Read-ReferenceFrameGateSpec') {
        $r = Read-ReferenceFrameGateSpec -Bytes $bytes -ProfileId ([string]$case.profile) -ClipId ([string]$case.clip)
        $results.Add([ordered]@{ ok = [bool]$r.ok; code = [string]$r.code; startFrame = $r.startFrame; processing = $r.processing; qualityMode = $r.qualityMode; disableLookAssist = $r.disableLookAssist })
    } elseif ($Call -ceq 'Get-ReferenceFrameGitBlobId') {
        $results.Add([ordered]@{ id = [string](Get-ReferenceFrameGitBlobId -Bytes $bytes) })
    } elseif ($Call -ceq 'ListVariableNames') {
        # every variable a fresh runspace knows, for the binding oracle's name half
        $fresh = [powershell]::Create()
        try { $names = @($fresh.AddCommand('Get-Variable').Invoke() | ForEach-Object { [string]$_.Name }) } finally { $fresh.Dispose() }
        $results.Add([ordered]@{ names = $names })
    } elseif ($Call -ceq 'BindOracle') {
        # the exact oracle: the script is INVOKED with the job's eleven arguments, and it bound iff its body ran. Each runs in a runspace of its own (a
        # parameter named $MyInvocation breaks the caller's own error handling when it runs in the caller's runspace).
        $oracleScript = Join-Path ([IO.Path]::GetDirectoryName($OutputPath)) "bind-oracle-$($results.Count).ps1"
        [IO.File]::WriteAllBytes($oracleScript, $bytes)
        $bound = $false
        $oracle = [powershell]::Create()
        try {
            [void]$oracle.AddCommand($oracleScript).AddParameters(@{ Exe = 'x'; Clip = 'x'; OutDir = 'x'; Commit = [string]$case.commit; ProfileId = [string]$case.profile
                Seconds = [int]$case.seconds; StartFrame = [int]$case.startFrame; PresentedFrames = [int]$case.presentedFrames; DisableLookAssist = $true
                PlaybackProcessing = [string]$case.processing; ExtraEnv = @{ A = '0' } })
            $out = $oracle.Invoke()
            $bound = (-not $oracle.HadErrors) -and (@($out | ForEach-Object { [string]$_ }) -contains 'BOUND')
        } catch { $bound = $false } finally { $oracle.Dispose() }
        $results.Add([ordered]@{ bound = [bool]$bound })
    } elseif ($Call -ceq 'Test-ReferenceFrameParentEnvironmentGuard') {
        $results.Add([ordered]@{ ok = [bool](Test-ReferenceFrameParentEnvironmentGuard -Text ([Text.Encoding]::UTF8.GetString($bytes))) })
    } elseif ($Call -ceq 'GuardLoadOracle') {
        # the exact oracle for the gate script an off job loads (r16, adversary r15 pass A1 and A2 on 0387711e): the script is DOT-SOURCED in a runspace of its
        # own and the guard is called as the job calls it, with no argument and then with a one-entry table; it loaded and bound iff both calls returned
        $oracleScript = Join-Path ([IO.Path]::GetDirectoryName($OutputPath)) "guard-oracle-$($results.Count).ps1"
        [IO.File]::WriteAllBytes($oracleScript, $bytes)
        $bound = $false
        $oracle = [powershell]::Create()
        try {
            [void]$oracle.AddScript("`$null = . '$($oracleScript.Replace("'", "''"))'; `$first = Test-GuiSmokeParentEnvironment; `$second = Test-GuiSmokeParentEnvironment -Environment @{ A = '0' }; if (`$null -ne `$first -and `$null -ne `$second) { 'BOUND' }")
            $out = $oracle.Invoke()
            $bound = (-not $oracle.HadErrors) -and (@($out | ForEach-Object { [string]$_ }) -contains 'BOUND')
        } catch { $bound = $false } finally { $oracle.Dispose() }
        $results.Add([ordered]@{ bound = [bool]$bound })
    } else {
        # a type accelerator registered in THIS process only (adversary pass-12 A3 on 5f2bb0c2): the venue's fresh pwsh never has it
        if ($null -ne $case.PSObject.Properties['accelerators']) {
            $accelerators = [psobject].Assembly.GetType('System.Management.Automation.TypeAccelerators')
            foreach ($accelerator in @($case.accelerators)) { [void]$accelerators::Remove([string]$accelerator.name); $accelerators::Add([string]$accelerator.name, [type][string]$accelerator.type) }
        }
        $results.Add([ordered]@{ ok = [bool](Test-ReferenceFrameCaptureParameters -Text ([Text.Encoding]::UTF8.GetString($bytes)) -StartFrame ([int]$case.startFrame) -PlaybackProcessing ([string]$case.processing) `
            -Seconds ([int]$case.seconds) -PresentedFrames ([int]$case.presentedFrames) -Commit ([string]$case.commit) -ProfileId ([string]$case.profile)) })
    }
}
[IO.File]::WriteAllText($OutputPath, (ConvertTo-Json -InputObject @($results) -Depth 4))
"""


def _run_generator_functions(tmp: Path, functions: str, call: str, payloads: list[dict]) -> list[dict]:
    harness = tmp / "function-harness.ps1"
    harness.write_text(_FUNCTION_HARNESS, encoding="utf-8")
    inputs, outputs = tmp / f"{call}.in.json", tmp / f"{call}.out.json"
    inputs.write_text(json.dumps(payloads), encoding="utf-8")
    proc = _run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(harness),
                 "-Generator", str(GENERATOR), "-Functions", functions, "-Call", call, "-InputPath", str(inputs), "-OutputPath", str(outputs)])
    if proc.returncode != 0:
        raise AssertionError(proc.stdout + proc.stderr)
    return json.loads(outputs.read_text(encoding="utf-8"))


@requires_pwsh
class GateSpecReaderDifferentialTests(unittest.TestCase):
    """Adversary A2 / A3 on 70af5ced (FIX-ROUND-CLASS-SWEEP-1 item 4): the generator's gate-spec reader against the canonical loader as an exact oracle.

    Inputs are generated from the committed spec (seeded): number spellings of the clip's startFrame, duplicate, case-variant and escaped keys, JSON types of
    the four gate fields, and document-level syntax. The oracle is tools/gates/output_budget.py load_json + validate_spec, narrowed only where the generator's
    own contract is documented as narrower (startFrame is an [int], so above 2147483647 is refused; a receipt profile is refused with its own code). The values
    are kept inside the canonical domain (processing 'subset', quality '1'), where the generator's wider value set ('' / 'auto', 0-2 digit quality) never
    applies. For every input the reader must accept exactly when the oracle does, with the oracle's values.

    Scope: this pins the reader's own fields (the four the job uses, the selector and the document syntax). Agreement on the fields the reader never reads is
    not claimed here: the generator runs the canonical validator itself after the reader (adversary A2 on 11337b8f), pinned end to end by
    GeneratorTests.test_a_spec_the_canonical_validator_refuses_for_a_field_the_job_does_not_read_is_refused."""

    PROFILE = "wb_locked"
    INT32_MAX = 2147483647

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="refframe-diff-")
        cls.tmp = Path(os.path.realpath(cls._tmp.name))
        cls.pristine = (ROOT / "tools" / "gates" / "output-budget.json").read_text(encoding="utf-8")

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def render(self, mutate=None, raw: dict[str, str] | None = None) -> bytes:
        spec = json.loads(self.pristine)
        profile = next(p for p in spec["profiles"] if p["id"] == self.PROFILE)
        clip = next(c for c in spec["clips"] if c["id"] == CLIP_ID)
        if mutate is not None:
            spec = mutate(spec, profile, clip) or spec
        text = json.dumps(spec, indent=2, ensure_ascii=False) + "\n"
        for sentinel, replacement in (raw or {}).items():
            self.assertEqual(text.count(sentinel), 1, sentinel)
            text = text.replace(sentinel, replacement)
        return text.encode("utf-8")

    def oracle(self, data: bytes, index: int):
        output_budget = _canonical_output_budget()
        path = self.tmp / f"oracle-{index}.json"
        path.write_bytes(data)
        try:
            spec = output_budget.validate_spec(output_budget.load_json(path))
            profile = next(p for p in spec["profiles"] if p["id"] == self.PROFILE)
            clip = next(c for c in spec["clips"] if c["id"] == CLIP_ID)
        except (output_budget.ContractError, StopIteration, KeyError, TypeError, AttributeError):
            return None
        if clip["startFrame"] > self.INT32_MAX:
            return None
        if profile["playbackProcessing"] == "receipt":
            return "RECEIPT"
        return {"startFrame": clip["startFrame"], "processing": profile["playbackProcessing"], "qualityMode": profile["qualityMode"],
                "disableLookAssist": profile["disableLookAssist"]}

    def generated_inputs(self) -> list[tuple[str, bytes]]:
        import random
        rng = random.Random(20261216)
        cases: list[tuple[str, bytes]] = [("pristine", self.render())]

        def at(where: str, key: str, sentinel_value: str = "__RAW__"):
            def mutate(spec, profile, clip):
                (profile if where == "profile" else clip)[key] = sentinel_value
            return mutate

        # number spellings of startFrame, each a raw JSON fragment (valid or not), over three value classes
        values = [0, 1, 80, 120] + [rng.randrange(0, 100000) for _ in range(6)] + [self.INT32_MAX - rng.randrange(0, 3) for _ in range(2)] \
            + [self.INT32_MAX + 1 + rng.randrange(0, 3) for _ in range(2)]
        for n in values:
            for form in (f"{n}", f"0{n}", f"00{n}", f"-{n}", f"+{n}", f"{n}.0", f"{n}e0", f"{n}E+0", f"{n}.5", f"\"{n}\"", f"[{n}]",
                         f" {n} ", f"0x{n:x}", f"{n}e1", f"-0{n}"):
                cases.append((f"startFrame={form!r}", self.render(at("clip", "startFrame"), {'"startFrame": "__RAW__"': f'"startFrame": {form}'})))
        for form in ("-0", "1e2", "1.2e2", "true", "false", "null", "{}", "[]", "NaN", "Infinity", "120 /* c */", "\"\""):
            cases.append((f"startFrame={form!r}", self.render(at("clip", "startFrame"), {'"startFrame": "__RAW__"': f'"startFrame": {form}'})))
        # the four gate fields: key spelling (exact, case variants, escaped first letter), duplicates, and JSON types
        fields = (("profile", "playbackProcessing", '"subset"', ('"receipt"', '"Subset"', '"subset' + chr(0x200B) + '"', '["subset"]', 'null', '1', 'true', '{}')),
                  ("profile", "qualityMode", '"1"', ('1', '["1"]', 'null', '"1\\n"', 'true')),
                  ("profile", "disableLookAssist", 'true', ('false', '"true"', '1', 'null', '[true]', '0')),
                  ("clip", "startFrame", '120', ('120.0', '"120"', 'null')))
        for where, key, good, others in fields:
            spellings = [key, key[0].upper() + key[1:], key.upper(), key.lower(), f"\\u{ord(key[0]):04x}{key[1:]}"]
            for spelling in spellings:
                for value in (good,) + others:
                    cases.append((f"{key} as {spelling!r}={value}",
                                  self.render(at(where, key), {f'"{key}": "__RAW__"': f'"{spelling}": {value}'})))
            for first in (good,) + others[:3]:
                for second in (good,) + others[:3]:
                    for spelling in (key, key[0].upper() + key[1:]):
                        cases.append((f"{key} dup {first} then {spelling!r} {second}",
                                      self.render(at(where, key), {f'"{key}": "__RAW__"': f'"{key}": {first}, "{spelling}": {second}'})))
        # document-level syntax and the selector
        pristine = self.render()
        cases += [("bom", b"\xef\xbb\xbf" + pristine), ("invalid-utf8", pristine.replace(b'"wb_locked"', b'"wb_locked\xff"', 1)),
                  ("trailing-garbage", pristine + b"x"), ("root-array", b"[" + pristine + b"]"),
                  ("comment", pristine.replace(b"{", b"{ // c\n", 1)),
                  ("trailing-comma-in-root", pristine.rstrip().rstrip(b"}") + b',"x":1,}'),
                  ("single-quoted-id", pristine.replace(b'"id": "wb_locked"', b"\"id\": 'wb_locked'", 1)),
                  ("root-key-case", pristine.replace(b'"profiles"', b'"Profiles"', 1)),
                  ("root-key-dup", pristine.replace(b'"clips"', b'"profiles": [], "clips"', 1))]

        def profiles_object(spec, profile, clip):
            spec["profiles"] = profile

        def id_value(value):
            def mutate(spec, profile, clip):
                profile["id"] = value
            return mutate
        cases += [("profiles-object", self.render(profiles_object)), ("id-array", self.render(id_value(["wb_locked"]))),
                  ("id-zwsp", self.render(id_value("wb_locked" + chr(0x200B)))), ("id-case", self.render(id_value("WB_locked")))]
        return cases

    def test_the_reader_accepts_exactly_what_the_canonical_loader_accepts_with_its_values(self) -> None:
        cases = self.generated_inputs()
        self.assertGreater(len(cases), 300)
        payloads = [{"b64": base64.b64encode(data).decode("ascii"), "profile": self.PROFILE, "clip": CLIP_ID} for _, data in cases]
        results = _run_generator_functions(self.tmp, "Test-ReferenceFrameOrdinalMember,Read-ReferenceFrameGateSpec", "Read-ReferenceFrameGateSpec", payloads)
        self.assertEqual(len(results), len(cases))
        accepted = refused = 0
        for index, ((label, data), got) in enumerate(zip(cases, results)):
            expected = self.oracle(data, index)
            with self.subTest(case=label):
                if expected is None:
                    self.assertFalse(got["ok"], f"the canonical loader refuses this input and the reader admitted it: {got}")
                    refused += 1
                elif expected == "RECEIPT":
                    self.assertFalse(got["ok"])
                    self.assertEqual(got["code"], "REFERENCE_FRAME_RECEIPT_PROFILE_UNSUPPORTED")
                    refused += 1
                else:
                    self.assertTrue(got["ok"], f"the canonical loader admits this input and the reader refused it: {got}")
                    self.assertEqual({k: got[k] for k in expected}, expected)
                    self.assertIs(type(got["startFrame"]), int)
                    accepted += 1
        # both sides of the oracle are exercised, never only refusals
        self.assertGreater(accepted, 20)
        self.assertGreater(refused, 200)

    def test_the_reader_accepts_any_nesting_depth_the_canonical_loader_accepts(self) -> None:
        # r14, adversary r14 pass on da9ee82f A5, its own input and its class: a field the job does not read (clip evidenceStatus, or a root key) holding
        # arrays nested 65 deep is canonical JSON the canonical loader accepts, and the reader's System.Text.Json default MaxDepth (64) refused the spec as
        # REFERENCE_FRAME_GATE_SPEC_INVALID. Depths on both sides of 64 and well past it, in arrays and in objects, at the clip and at the root: the reader
        # accepts exactly when the oracle does, with the oracle's values.
        def nested(depth: int, kind: str) -> str:
            return ("[" * depth + "null" + "]" * depth) if kind == "array" else ('{"a":' * depth + "null" + "}" * depth)
        cases: list[tuple[str, bytes]] = []
        for depth in (1, 62, 63, 64, 65, 66, 100, 128, 400):
            for kind in ("array", "object"):
                cases.append((f"clip-{kind}-{depth}", self.render(lambda spec, profile, clip: clip.__setitem__("evidenceStatus", "__RAW__"),
                                                                  {'"evidenceStatus": "__RAW__"': '"evidenceStatus": ' + nested(depth, kind)})))
                cases.append((f"root-{kind}-{depth}", self.render(lambda spec, profile, clip: spec.__setitem__("zzDepth", "__RAW__"),
                                                                  {'"zzDepth": "__RAW__"': '"zzDepth": ' + nested(depth, kind)})))
        # r14, adversary r14 pass A2 on ec0bd66e, its own inputs: keys equal ignoring case inside a free-form field are canonical (only the root and the
        # profile and clip rows have a fixed key set), alone and wrapped in 65 arrays
        for depth in (0, 1, 65):
            cases.append((f"clip-case-variant-keys-{depth}", self.render(lambda spec, profile, clip: clip.__setitem__("evidenceStatus", "__RAW__"),
                                                                         {'"evidenceStatus": "__RAW__"': '"evidenceStatus": ' + "[" * depth + '{"a":null,"A":null}' + "]" * depth})))
        payloads = [{"b64": base64.b64encode(data).decode("ascii"), "profile": self.PROFILE, "clip": CLIP_ID} for _, data in cases]
        results = _run_generator_functions(self.tmp, "Test-ReferenceFrameOrdinalMember,Read-ReferenceFrameGateSpec", "Read-ReferenceFrameGateSpec", payloads)
        self.assertEqual(len(results), len(cases))
        accepted = 0
        for index, ((label, data), got) in enumerate(zip(cases, results)):
            expected = self.oracle(data, 10000 + index)
            with self.subTest(case=label):
                if expected is None:
                    # an extra key the canonical validator refuses is not the reader's contract (class docstring: the generator runs the canonical
                    # validator itself after the reader); this test pins the other direction, the one A5 broke
                    continue
                else:
                    self.assertTrue(got["ok"], f"adversary r14 A5: the canonical loader admits this nesting and the reader refused it: {got}")
                    self.assertEqual({k: got[k] for k in expected}, expected)
                    accepted += 1
        # every clip case (9 depths x arrays and objects) is canonical; a root key the job does not know is refused by the canonical validator, so the
        # root cases pin only that the reader never crashes on them
        self.assertGreaterEqual(accepted, 18, "the oracle admitted too few of the depth inputs for the comparison to mean anything")

    @staticmethod
    def spelled_strings(seed: int, count: int) -> list[tuple[str, str]]:
        """`count` seeded pairs (JSON spelling, a second spelling of the SAME string): 1-4 atoms, each a lone high or low surrogate, a surrogate pair, a BMP
        letter, an ASCII letter, a quote or a backslash, and each atom written as a \\u escape (either hex case) or raw (never raw for a lone surrogate, which
        UTF-8 cannot carry). The second spelling re-draws every escape choice, so the two decode to the same string by construction."""
        import random
        rng = random.Random(seed)

        def atoms() -> list[str]:
            kinds = [lambda: chr(rng.randrange(0xD800, 0xDC00)), lambda: chr(rng.randrange(0xDC00, 0xE000)),
                     lambda: chr(0x1F600 + rng.randrange(0, 64)), lambda: chr(rng.choice((0x00E9, 0x03A9, 0x4E2D, 0x2019))),
                     lambda: rng.choice("aAzZ_"), lambda: rng.choice('"\\')]
            return [rng.choice(kinds)() for _ in range(rng.randrange(1, 5))]

        def spell(parts: list[str]) -> str:
            out = []
            for ch in parts:
                units = [ch] if ord(ch) < 0x10000 else [chr(0xD800 + ((ord(ch) - 0x10000) >> 10)), chr(0xDC00 + ((ord(ch) - 0x10000) & 0x3FF))]
                lone = len(units) == 1 and 0xD800 <= ord(ch) < 0xE000
                if lone or rng.random() < 0.5:
                    out.append("".join(("\\u%04X" if rng.random() < 0.5 else "\\u%04x") % ord(u) for u in units))
                elif ch == '"':
                    out.append('\\"')
                elif ch == "\\":
                    out.append("\\\\")
                else:
                    out.append(ch)
            return "".join(out)
        pairs = []
        for _ in range(count):
            parts = atoms()
            pairs.append((spell(parts), spell(parts)))
        return pairs

    def test_the_reader_agrees_with_the_canonical_loader_on_every_member_name_and_string_spelling(self) -> None:
        # r15, adversary r14 pass A1 on d9749c9e, its own input and its class (FIX-ROUND-CLASS-SWEEP-1 item 4: a differential over generated inputs against the
        # canonical loader as the exact oracle): {"\uD800":null} as the selected clip's evidenceStatus is canonical (Python strings hold a lone surrogate), and
        # System.Text.Json fails on a lone surrogate wherever it decodes the name, so the reader refused the spec as REFERENCE_FRAME_GATE_SPEC_INVALID. Seeded
        # member names and string values, each spelled with lone surrogates, pairs, escapes and raw text: one member; the same name twice in two spellings (an
        # exact duplicate, which load_json refuses); two different names; the name beside an ASCII case variant (free-form, canonical); a string value; and the
        # selected profile's id spelled with escapes or with a surrogate appended. The reader accepts exactly when the oracle does, with the oracle's values.
        def evidence(raw_value: str):
            return self.render(lambda spec, profile, clip: clip.__setitem__("evidenceStatus", "__RAW__"), {'"evidenceStatus": "__RAW__"': '"evidenceStatus": ' + raw_value})
        cases: list[tuple[str, bytes]] = [("adversary-d9749c9e-A1", evidence('{"\\uD800":null}'))]
        for index, (first, again) in enumerate(self.spelled_strings(20261218, 40)):
            other = self.spelled_strings(7000 + index, 1)[0][0]
            cases += [(f"name-{index}", evidence('{"' + first + '":null}')),
                      (f"name-dup-{index}", evidence('{"' + first + '":null,"' + again + '":1}')),
                      (f"name-two-{index}", evidence('{"' + first + '":null,"' + other + '":1}')),
                      (f"name-case-{index}", evidence('{"' + first + 'a":null,"' + again + 'A":1}')),
                      (f"value-{index}", evidence('"' + first + '"'))]
        for index, (first, _again) in enumerate(self.spelled_strings(20261219, 8)):
            escaped_id = "".join(("\\u%04x" % ord(ch)) if ch in "wbl_d" else ch for ch in self.PROFILE)
            cases += [(f"profile-id-escaped-{index}", self.render(lambda spec, profile, clip: profile.__setitem__("id", "__RAW__"), {'"id": "__RAW__"': f'"id": "{escaped_id}"'})),
                      (f"profile-id-plus-{index}", self.render(lambda spec, profile, clip: profile.__setitem__("id", "__RAW__"), {'"id": "__RAW__"': f'"id": "{self.PROFILE}{first}"'}))]

            # siblings of the class: the id of a profile or clip row that is NOT selected is read by the selector too (each row's id is compared)
            def other_row_id(table: str):
                def mutate(spec, profile, clip):
                    selected = profile if table == "profiles" else clip
                    next(row for row in spec[table] if row is not selected)["id"] = "__RAW__"
                return mutate
            cases += [(f"other-profile-id-{index}", self.render(other_row_id("profiles"), {'"id": "__RAW__"': f'"id": "{first}"'})),
                      (f"other-clip-id-{index}", self.render(other_row_id("clips"), {'"id": "__RAW__"': f'"id": "{first}"'}))]
        payloads = [{"b64": base64.b64encode(data).decode("ascii"), "profile": self.PROFILE, "clip": CLIP_ID} for _, data in cases]
        results = _run_generator_functions(self.tmp, "Test-ReferenceFrameOrdinalMember,Read-ReferenceFrameGateSpec", "Read-ReferenceFrameGateSpec", payloads)
        self.assertEqual(len(results), len(cases))
        accepted = refused = 0
        for index, ((label, data), got) in enumerate(zip(cases, results)):
            expected = self.oracle(data, 20000 + index)
            with self.subTest(case=label):
                if expected is None:
                    self.assertFalse(got["ok"], f"the canonical loader refuses this input and the reader admitted it: {got}")
                    refused += 1
                else:
                    self.assertTrue(got["ok"], f"adversary r14 A1 on d9749c9e: the canonical loader admits this spelling and the reader refused it: {got}")
                    self.assertEqual({k: got[k] for k in expected}, expected)
                    accepted += 1
        # both sides of the oracle are exercised: the duplicates are refused, the rest admitted
        self.assertGreater(accepted, 100)
        self.assertGreater(refused, 30)

    def test_the_blob_proof_is_git_s_own_object_id_over_the_bytes_read(self) -> None:
        # adversary A3 on cc0944cb (FIX-ROUND-CLASS-SWEEP-1 item 4): the proof that the bytes in memory ARE the committed blob is git's object id, so it is checked
        # against exact oracles over generated inputs -- hashlib over git's object header, and git hash-object itself for a sample -- including the empty blob,
        # CRLF, NUL bytes, a BOM and lengths across the decimal-width boundaries of the header.
        import random
        rng = random.Random(20261216)
        inputs = [b"", b"\n", b"\r\n", b"\x00", b"\xef\xbb\xbf{}", self.pristine.encode("utf-8"), self.render()]
        inputs += [bytes(rng.randrange(256) for _ in range(n)) for n in (1, 9, 10, 11, 99, 100, 101, 999, 1000, 1001, 4096)]
        inputs += [rng.choice((b"\r\n", b"\n", b"\x00", b"a")) * rng.randrange(1, 300) for _ in range(20)]
        payloads = [{"b64": base64.b64encode(data).decode("ascii")} for data in inputs]
        results = _run_generator_functions(self.tmp, "Get-ReferenceFrameGitBlobId", "Get-ReferenceFrameGitBlobId", payloads)
        self.assertEqual(len(results), len(inputs))
        for index, (data, got) in enumerate(zip(inputs, results)):
            with self.subTest(index=index, length=len(data)):
                self.assertEqual(got["id"], hashlib.sha1(b"blob %d\x00" % len(data) + data).hexdigest())
                if index < 8:
                    git_id = subprocess.run(["git", "hash-object", "--stdin"], input=data, capture_output=True, check=True).stdout.decode().strip()
                    self.assertEqual(got["id"], git_id)


@requires_pwsh
class CaptureScriptParameterCheckTests(unittest.TestCase):
    """Adversary A1 on 70af5ced: the tooling commit's capture script must DECLARE each argument the job passes, in its script-level param block and in
    the type the job hands it. Text that merely spells the declaration (a comment, a string, a nested function's param) is not one."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="refframe-capparam-")
        cls.tmp = Path(os.path.realpath(cls._tmp.name))
        cls.text = CAPTURE.read_text(encoding="utf-8")

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def variants(self) -> list[tuple]:
        cases = [(label, body, expected, 120, "subset") for label, body, expected in self.declaration_variants()]
        text = self.text
        # adversary A1 on cc0944cb, its own inputs, and the rest of its class: EVERY argument the job passes must bind its value, and nothing else in the param
        # block may stop the binding (an alias that collides, a parameter named like a common parameter, a mandatory parameter the job never passes)
        cases += [("adversary-A1-seconds-range", text.replace("[int]$Seconds = 30,", "[ValidateRange(10, 29)][int]$Seconds = 29,"), False, 120, "subset"),
                  ("seconds-range-holding-the-value", text.replace("[int]$Seconds = 30,", "[ValidateRange(10, 30)][int]$Seconds = 29,"), True, 120, "subset"),
                  ("adversary-A1-alias-extra-env", text.replace("[int]$SettleMs = 3000,", "[Alias('ExtraEnv')][int]$SettleMs = 3000,"), False, 120, "subset"),
                  ("alias-by-its-full-type-name", text.replace("[int]$SettleMs = 3000,", "[System.Management.Automation.AliasAttribute('ExtraEnv')][int]$SettleMs = 3000,"), False, 120, "subset"),
                  ("unresolvable-attribute", text.replace("[int]$SettleMs = 3000,", "[NoSuchAttributeAnywhere()][int]$SettleMs = 3000,"), False, 120, "subset"),
                  ("validate-range-on-an-unpassed-parameter",text.replace("[int]$SettleMs = 3000,", "[ValidateRange(0, 10)][int]$SettleMs = 3000,"), True, 120, "subset"),
                  ("alias-on-a-passed-parameter", text.replace("[Parameter(Mandatory = $true)][string]$Clip,", "[Parameter(Mandatory = $true)][Alias('Input')][string]$Clip,"), False, 120, "subset"),
                  ("presented-frames-range-without-auto", text.replace("[int]$PresentedFrames = -1,", "[ValidateRange(0, 100000)][int]$PresentedFrames = 0,"), False, 120, "subset"),
                  ("profile-id-set-without-the-profile", text.replace("[string]$ProfileId = 'shipping-default',", "[ValidateSet('shipping-default')][string]$ProfileId = 'shipping-default',"), False, 120, "subset"),
                  ("profile-id-set-with-the-profile", text.replace("[string]$ProfileId = 'shipping-default',", "[ValidateSet('shipping-default', 'wb_locked')][string]$ProfileId = 'shipping-default',"), True, 120, "subset"),
                  ("commit-pattern", text.replace("[string]$Commit = '',", "[ValidatePattern('^x')][string]$Commit = '',"), False, 120, "subset"),
                  ("exe-validate-script", text.replace("[Parameter(Mandatory = $true)][string]$Exe,", "[Parameter(Mandatory = $true)][ValidateScript({ $false })][string]$Exe,"), False, 120, "subset"),
                  ("seconds-wrong-type", text.replace("[int]$Seconds = 30,", "[byte]$Seconds = 30,"), False, 120, "subset"),
                  ("new-mandatory-parameter", text.replace("[string]$Commit = '',", "[string]$Commit = '',\n    [Parameter(Mandatory = $true)][string]$Venue,"), False, 120, "subset"),
                  ("new-optional-parameter", text.replace("[string]$Commit = '',", "[string]$Commit = '',\n    [string]$Venue = '',"), True, 120, "subset"),
                  ("parameter-set-on-a-passed-parameter", text.replace("[Parameter(Mandatory = $true)][string]$Exe,", "[Parameter(Mandatory = $true, ParameterSetName = 'a')][string]$Exe,"), False, 120, "subset"),
                  ("common-parameter-name", text.replace("[int]$SettleMs = 3000,", "[int]$ErrorAction = 3000,"), False, 120, "subset"),
                  ("common-parameter-alias-name", text.replace("[int]$SettleMs = 3000,", "[int]$ea = 3000,"), False, 120, "subset"),
                  ("cmdlet-binding-with-arguments", text.replace("[CmdletBinding()]", "[CmdletBinding(SupportsShouldProcess = $true)]"), False, 120, "subset"),
                  # a parsable script whose dynamicparam block can add parameters the check never sees (the body moves into an end block)
                  ("dynamic-param-block", text.replace("[hashtable]$ExtraEnv = @{}\n)\n", "[hashtable]$ExtraEnv = @{}\n)\ndynamicparam { }\nend {\n", 1) + "\n}\n", False, 120, "subset")]
        # adversary A1 on dfa94523, its own inputs, and the rest of its class: binding builds EVERY parameter's metadata and converts every unbound default, so a
        # duplicated attribute, an attribute whose constructor throws, a type that does not resolve, a default that is code or does not convert stops it as well
        cases += [("adversary-A1-duplicate-parameter-attribute", text.replace("[int]$Seconds = 30,", "[Parameter()][Parameter(Mandatory=$true)][int]$Seconds = 30,"), False, 120, "subset"),
                  ("adversary-A1-inverted-range-on-an-unpassed-parameter", text.replace("[int]$SettleMs = 3000,", "[ValidateRange(20,10)][int]$SettleMs = 3000,"), False, 120, "subset"),
                  ("adversary-A1-unresolvable-type-on-an-unpassed-parameter", text.replace("[int]$SettleMs = 3000,", "[NoSuchTypeHere]$SettleMs = 3000,"), False, 120, "subset"),
                  ("duplicate-validate-set", text.replace("[ValidateSet('', 'auto', 'receipt', 'subset')]", "[ValidateSet('', 'auto', 'receipt', 'subset')][ValidateSet('subset')]"), False, 120, "subset"),
                  ("inverted-range-on-a-passed-parameter", text.replace("[ValidateRange(0, 2147483647)]", "[ValidateRange(2147483647, 0)]"), False, 120, "subset"),
                  ("default-is-code", text.replace("[int]$SettleMs = 3000,", "[int]$SettleMs = (Get-Random),"), False, 120, "subset"),
                  ("default-does-not-convert", text.replace("[int]$SettleMs = 3000,", "[int]$SettleMs = 'abc',"), False, 120, "subset"),
                  ("default-expandable-string", text.replace("[string]$DropFrameMode = 'off',", "[string]$DropFrameMode = \"$env:X\","), False, 120, "subset"),
                  ("validate-set-on-an-unpassed-parameter-without-its-default", text.replace("[ValidateSet('off','on','persisted')]", "[ValidateSet('on','persisted')]"), True, 120, "subset"),
                  ("untyped-unpassed-parameter-with-a-constant-default", text.replace("[int]$SettleMs = 3000,", "$SettleMs = 3000,"), True, 120, "subset"),
                  ("negative-constant-default", text.replace("[int]$SettleMs = 3000,", "[int]$SettleMs = -5,"), True, 120, "subset")]
        # adversary A3 on ecf8ffd5, its own input, and its class: a default is judged by what BINDING accepts for its type, not by a general conversion
        # ([bool]'false' converts to $true, while binding raises ParameterArgumentTransformationError)
        added = "[int]$SettleMs = 3000,"
        cases += [(label, text.replace(added, added + "\n    " + declaration + ","), expected, 120, "subset") for label, declaration, expected in (
                  ("adversary-A3-bool-from-a-string", "[bool]$CaptureDiagnostics = 'false'", False),
                  ("bool-from-a-boolean", "[bool]$CaptureDiagnostics = $false", True),
                  ("switch-from-a-string", "[switch]$Quiet = 'no'", False),
                  ("int-from-a-numeric-string", "[int]$Budget = '3000'", False),
                  ("int-from-an-overflowing-number", "[int]$Budget = 3000000000", False),
                  ("long-from-a-number", "[long]$Budget = 3000000000", True),
                  ("double-from-a-number", "[double]$Ratio = 1.5", True),
                  ("string-from-a-number", "[string]$Label = 5", False),
                  ("string-array-from-a-string", "[string[]]$Labels = 'a'", True),
                  ("typed-null-default", "[int]$Budget = $null", False),
                  ("hashtable-from-a-string", "[hashtable]$More = 'x'", False),
                  ("untyped-string-default", "$Label = 'false'", True))]
        # adversary A4 on ecf8ffd5, its own inputs, and its class: a parameter named like a read-only or automatic variable stops binding (VariableNotWritable)
        cases += [(label, text.replace(added, added + "\n    " + declaration + ","), expected, 120, "subset") for label, declaration, expected in (
                  ("adversary-A4-pid", "[int]$PID = 7", False),
                  ("adversary-A4-host", "[string]$Host = 'fixture'", False),
                  ("adversary-A4-psversiontable", "[string]$PSVersionTable = 'fixture'", False),
                  ("pid-in-another-case", "[int]$pid = 7", False),
                  ("automatic-args", "[string]$args = ''", False),
                  ("automatic-input", "[string]$input = ''", False),
                  ("automatic-psitem", "[string]$PSItem = ''", False),
                  ("automatic-myinvocation", "[string]$MyInvocation = ''", False),
                  ("automatic-psboundparameters", "[string]$PSBoundParameters = ''", False),
                  ("automatic-execution-context", "[string]$ExecutionContext = ''", False),
                  ("automatic-psscriptroot", "[string]$PSScriptRoot = ''", False),
                  ("automatic-lastexitcode", "[int]$LASTEXITCODE = 0", False),
                  ("braced-name", "[string]${Odd Name} = ''", False),
                  ("ordinary-new-name", "[int]$Budget = 7", True))]
        # adversary A2 on 43b899b6, its own input, and its class: what PowerShell checks before the parameters bind, against the venue's host
        cases += [("adversary-A2-requires-version", "#Requires -Version 99.0\n" + text, False, 120, "subset"),
                  ("requires-module", "#Requires -Modules NoSuchModuleAnywhere\n" + text, False, 120, "subset"),
                  ("requires-administrator", "#Requires -RunAsAdministrator\n" + text, False, 120, "subset"),
                  ("requires-edition", "#Requires -PSEdition Desktop\n" + text, False, 120, "subset"),
                  ("using-namespace", "using namespace System.Text\n" + text, False, 120, "subset"),
                  ("requires-in-a-plain-comment-is-not-a-requirement", "# Requires -Version 99.0 (prose, not a directive)\n" + text, True, 120, "subset")]
        # adversary A2 on cc0944cb: the job now passes -PlaybackProcessing even when the profile's mode is '' (it no longer leaves it to the default), so the
        # set must admit '' then, and a mandatory -PlaybackProcessing cannot bind ''
        cases += [("set-without-the-empty-mode-when-none-is-passed", text.replace("[ValidateSet('', 'auto', 'receipt', 'subset')]", "[ValidateSet('auto', 'receipt', 'subset')]"), False, 120, ""),
                  ("mandatory-processing-when-none-is-passed", text.replace("[ValidateSet('', 'auto', 'receipt', 'subset')][string]$PlaybackProcessing", "[Parameter(Mandatory = $true)][ValidateSet('', 'auto', 'receipt', 'subset')][string]$PlaybackProcessing"), False, 120, "")]
        # adversary A3 on 11337b8f, its own input, and the rest of its class: an attribute that can refuse the value the job hands the parameter
        cases += [("adversary-A3-validatescript", text.replace("[hashtable]$ExtraEnv = @{}", "[ValidateScript({ $_.Count -le 1 })][hashtable]$ExtraEnv = @{}"), False, 120, "subset"),
                  ("validatecount-on-extraenv", text.replace("[hashtable]$ExtraEnv = @{}", "[ValidateCount(0, 1)][hashtable]$ExtraEnv = @{}"), False, 120, "subset"),
                  ("allownull-on-extraenv", text.replace("[hashtable]$ExtraEnv = @{}", "[AllowNull()][hashtable]$ExtraEnv = @{}"), False, 120, "subset"),
                  # r3 (adversary A2 on cc0944cb): the job now always passes -DisableLookAssist:$true or :$false, so a mandatory switch binds
                  ("mandatory-look-assist", text.replace("[switch]$DisableLookAssist,", "[Parameter(Mandatory = $true)][switch]$DisableLookAssist,"), True, 120, "subset"),
                  ("range-excludes-start-frame", text.replace("[ValidateRange(0, 2147483647)]", "[ValidateRange(0, 100)]"), False, 120, "subset"),
                  ("range-includes-start-frame", text.replace("[ValidateRange(0, 2147483647)]", "[ValidateRange(0, 100)]"), True, 80, "subset"),
                  ("range-from-a-variable", text.replace("[ValidateRange(0, 2147483647)]", "[ValidateRange(0, $max)]"), False, 120, "subset"),
                  ("set-without-the-mode", text.replace("[ValidateSet('', 'auto', 'receipt', 'subset')]", "[ValidateSet('', 'auto', 'receipt')]"), False, 120, "subset"),
                  ("set-with-the-mode-in-another-case", text.replace("[ValidateSet('', 'auto', 'receipt', 'subset')]", "[ValidateSet('', 'auto', 'receipt', 'Subset')]"), False, 120, "subset"),
                  ("set-without-the-mode-when-none-is-passed", text.replace("[ValidateSet('', 'auto', 'receipt', 'subset')]", "[ValidateSet('', 'auto', 'receipt')]"), True, 120, ""),
                  ("two-type-constraints", text.replace("[hashtable]$ExtraEnv = @{}", "[object][hashtable]$ExtraEnv = @{}"), False, 120, "subset")]
        return cases

    def declaration_variants(self) -> list[tuple[str, str, bool]]:
        text = self.text
        declarations = {"StartFrame": "[ValidateRange(0, 2147483647)][int]$StartFrame = 0,", "DisableLookAssist": "[switch]$DisableLookAssist,",
                        "PlaybackProcessing": "[ValidateSet('', 'auto', 'receipt', 'subset')][string]$PlaybackProcessing = '',",
                        "ExtraEnv": "[hashtable]$ExtraEnv = @{}"}
        for anchor in declarations.values():
            self.assertEqual(text.count(anchor), 1, f"mutation anchor vanished: {anchor}")
        renamed = text.replace("[hashtable]$ExtraEnv = @{}", "[hashtable]$CaptureEnvironment = @{}").replace("$ExtraEnv", "$CaptureEnvironment")
        cases = [("committed", text, True),
                 ("adversary-A1-comment", "# Former parameter: [hashtable]$ExtraEnv\n" + renamed, False),
                 ("string-literal", renamed + "\n$note = '[hashtable]$ExtraEnv'\n", False),
                 ("here-string", renamed + "\n$note = @'\n[hashtable]$ExtraEnv\n'@\n", False),
                 ("nested-function-param", renamed + "\nfunction Get-Unused { param([hashtable]$ExtraEnv) $ExtraEnv }\n", False),
                 ("wrong-type", text.replace("[hashtable]$ExtraEnv = @{}", "[string]$ExtraEnv = ''"), False),
                 ("untyped", text.replace("[hashtable]$ExtraEnv = @{}", "$ExtraEnv = @{}"), False),
                 ("unparsable", text + "\nfunction Broken {\n", False),
                 ("full-type-name", text.replace("[hashtable]$ExtraEnv", "[System.Collections.Hashtable]$ExtraEnv"), True),
                 ("name-case", text.replace("[hashtable]$ExtraEnv = @{}", "[hashtable]$extraenv = @{}"), True)]
        for name, declaration in declarations.items():
            if name == "ExtraEnv":
                continue   # the adversary's own case above (removing the last declaration would leave a trailing comma, a parse error)
            cases.append((f"{name}-only-in-a-comment", text.replace(declaration, "").replace("[CmdletBinding()]", f"# {declaration}\n[CmdletBinding()]", 1), False))
        return cases

    def test_only_a_real_declaration_of_each_argument_in_its_type_that_binds_the_jobs_value_passes(self) -> None:
        cases = self.variants()
        for label, body, *_ in cases:
            if label != "committed":
                self.assertNotEqual(body, self.text, f"{label}: mutation anchor vanished")
        # the job's other values: -Seconds 30, -PresentedFrames -1 (auto), a 40-hex -Commit and the wb_locked -ProfileId
        payloads = [{"b64": base64.b64encode(body.encode("utf-8")).decode("ascii"), "startFrame": start, "processing": processing,
                     "seconds": 30, "presentedFrames": -1, "commit": "0123456789abcdef0123456789abcdef01234567", "profile": "wb_locked"}
                    for _, body, _, start, processing in cases]
        results = _run_generator_functions(self.tmp, "Get-ReferenceFrameConstantValue,Get-ReferenceFrameNamedType,Test-ReferenceFrameCaptureParameters", "Test-ReferenceFrameCaptureParameters", payloads)
        self.assertEqual(len(results), len(cases))
        for (label, _, expected, _, _), got in zip(cases, results):
            with self.subTest(case=label):
                self.assertIs(got["ok"], expected)

    def test_a_type_or_attribute_name_only_this_process_resolves_is_refused(self) -> None:
        # adversary pass-12 A3 on 5f2bb0c2, its own input, and its class: the check resolved each type and attribute name in the generator's own process, whose
        # type accelerators a caller that runs it with & can extend, so [ReferenceFrameInt]$StartFrame passed as Int32 and then failed to resolve in the venue's
        # fresh pwsh. Names are now judged by an exact table of spellings every pwsh resolves alike; a class or enum the script defines is refused too.
        text = self.text
        int32 = [{"name": "ReferenceFrameInt", "type": "System.Int32"}]
        range_attribute = [{"name": "ReferenceFrameRange", "type": "System.Management.Automation.ValidateRangeAttribute"},
                           {"name": "ReferenceFrameRangeAttribute", "type": "System.Management.Automation.ValidateRangeAttribute"}]
        start = "[ValidateRange(0, 2147483647)][int]$StartFrame"
        cases = [("adversary-A3-accelerator-type", text.replace(start, "[ValidateRange(0, 2147483647)][ReferenceFrameInt]$StartFrame"), False, int32),
                 ("accelerator-attribute", text.replace(start, "[ReferenceFrameRange(0, 2147483647)][int]$StartFrame"), False, range_attribute),
                 ("accelerator-type-on-an-unpassed-parameter", text.replace("[int]$SettleMs = 3000,", "[ReferenceFrameInt]$SettleMs = 3000,"), False, int32),
                 ("script-class", text + "\nclass ReferenceFrameUnused { [int]$Value }\n", False, []),
                 ("full-type-name-is-still-admitted", text.replace(start, "[ValidateRange(0, 2147483647)][System.Int32]$StartFrame"), True, int32),
                 ("full-attribute-name-is-still-admitted", text.replace(start, "[System.Management.Automation.ValidateRangeAttribute(0, 2147483647)][int]$StartFrame"), True, [])]
        for label, body, _, _ in cases:
            self.assertNotEqual(body, text, f"{label}: mutation anchor vanished")
        payloads = [{"b64": base64.b64encode(body.encode("utf-8")).decode("ascii"), "startFrame": 120, "processing": "subset", "seconds": 30, "presentedFrames": -1,
                     "commit": "0123456789abcdef0123456789abcdef01234567", "profile": "wb_locked", "accelerators": accelerators}
                    for _, body, _, accelerators in cases]
        results = _run_generator_functions(self.tmp, "Get-ReferenceFrameConstantValue,Get-ReferenceFrameNamedType,Test-ReferenceFrameCaptureParameters",
                                           "Test-ReferenceFrameCaptureParameters", payloads)
        self.assertEqual(len(results), len(cases))
        for (label, _, expected, _), got in zip(cases, results):
            with self.subTest(case=label):
                self.assertIs(got["ok"], expected)

    # The job's eleven arguments, as the oracle script declares them (the extra parameter under test goes after them)
    ORACLE_HEAD = ("[CmdletBinding()]\nparam(\n    [Parameter(Mandatory = $true)][string]$Exe,\n    [Parameter(Mandatory = $true)][string]$Clip,\n"
                   "    [Parameter(Mandatory = $true)][string]$OutDir,\n    [string]$Commit = '',\n    [string]$ProfileId = '',\n    [int]$Seconds = 30,\n"
                   "    [int]$StartFrame = 0,\n    [int]$PresentedFrames = -1,\n    [switch]$DisableLookAssist,\n    [string]$PlaybackProcessing = '',\n"
                   "    [hashtable]$ExtraEnv = @{},\n")

    def test_the_check_never_admits_a_declaration_powershell_binding_refuses(self) -> None:
        # Differential (FIX-ROUND-CLASS-SWEEP-1 item 4) for adversary A3 and A4 on ecf8ffd5: the exact oracle is PowerShell's own parameter binding. Every
        # generated (type, default) pair and every variable name a fresh runspace knows (plus the automatic variables) is declared after the job's eleven
        # arguments in a small script, which is then INVOKED with the job's arguments. The check may refuse a script that binds (it is conservative), but it
        # must never admit one whose binding fails.
        types = ["", "[string]", "[string[]]", "[int]", "[long]", "[double]", "[int[]]", "[bool]", "[switch]", "[hashtable]"]
        defaults = ["'false'", "'true'", "'abc'", "'5'", "''", "5", "-5", "0", "1", "3000000000", "-3000000000", "1.5", "$true", "$false", "$null", "@{}"]
        extras = [f"{type_}$Extra = {default}" for type_ in types for default in defaults]
        names = _run_generator_functions(self.tmp, "Get-ReferenceFrameConstantValue,Get-ReferenceFrameNamedType,Test-ReferenceFrameCaptureParameters", "ListVariableNames", [{"b64": ""}])[0]["names"]
        self.assertIn("PID", names, "the fresh runspace listed no variables: the name half of this oracle is vacuous")
        extras += ["[string]${" + name.replace("}", "`}") + "} = ''" for name in names + ["args", "input", "this", "_", "PSItem", "MyInvocation", "PSBoundParameters",
                   "PSScriptRoot", "PSCommandPath", "ExecutionContext", "Error", "Matches", "LASTEXITCODE", "PSCmdlet", "foreach", "switch", "Event", "Sender"]]
        payloads = [{"b64": base64.b64encode((self.ORACLE_HEAD + "    " + extra + "\n)\n'BOUND'\n").encode("utf-8")).decode("ascii"), "startFrame": 120,
                     "processing": "subset", "seconds": 30, "presentedFrames": -1, "commit": "0123456789abcdef0123456789abcdef01234567", "profile": "wb_locked"}
                    for extra in extras]
        checked = _run_generator_functions(self.tmp, "Get-ReferenceFrameConstantValue,Get-ReferenceFrameNamedType,Test-ReferenceFrameCaptureParameters", "Test-ReferenceFrameCaptureParameters", payloads)
        bound = _run_generator_functions(self.tmp, "Get-ReferenceFrameConstantValue,Get-ReferenceFrameNamedType,Test-ReferenceFrameCaptureParameters", "BindOracle", payloads)
        self.assertEqual((len(checked), len(bound)), (len(extras), len(extras)))
        admitted_but_unbindable = [extra for extra, c, b in zip(extras, checked, bound) if c["ok"] and not b["bound"]]
        self.maxDiff = None
        self.assertEqual(admitted_but_unbindable, [], "the check admits declarations PowerShell's binding refuses")
        # not vacuous: the check admits the ordinary declarations, and binding refuses some of the generated ones
        self.assertGreaterEqual(sum(1 for c in checked if c["ok"]), 20, "the check admits almost nothing: the soundness half proves little")
        self.assertGreater(sum(1 for b in bound if not b["bound"]), 0, "binding refused nothing: the oracle cannot tell the check's mistakes")

    def test_the_guard_check_never_admits_a_gate_script_the_jobs_load_and_two_calls_refuse(self) -> None:
        # Differential (FIX-ROUND-CLASS-SWEEP-1 item 4) for r16, adversary r15 pass A1 and A2 on 0387711e: the exact oracle is PowerShell itself, loading
        # the gate script as an off job does (dot-sourced) and calling the guard as the job does (no argument, then -Environment with a one-entry table).
        # Generated: every default of -Environment (in a param() block and in the function-name form), every (type, default) of a script-level parameter,
        # and the #Requires / using / class lines a script can carry. The check may refuse a script that loads (it is conservative); it must never admit
        # one that does not. A1 was the -Environment default the no-argument call binds; A2 was the enclosing script, whose load the check never judged.
        guard_body = " [pscustomobject]@{ verdict = 'OK'; option = ''; message = 'OK' } }\n"
        defaults = ["", " = 'false'", " = 'abc'", " = ''", " = 5", " = -5", " = 1.5", " = $true", " = $false", " = $null", " = @{}", " = @{ A = 1 }",
                    " = (Get-Date)", " = @()", " = [ordered]@{}"]
        scripts = [(f"param-block environment{d}", "function Test-GuiSmokeParentEnvironment {\n    param([hashtable]$Environment" + d + ")\n" + guard_body) for d in defaults]
        scripts += [(f"function-form environment{d}", "function Test-GuiSmokeParentEnvironment([hashtable]$Environment" + d + ") {" + guard_body) for d in defaults]
        guard = "function Test-GuiSmokeParentEnvironment {\n    param([hashtable]$Environment = $null)\n" + guard_body
        for type_ in ("", "[string]", "[int]", "[bool]", "[hashtable]"):
            scripts += [(f"script-param {type_}$GateLoadBudget{d}", f"param({type_}$GateLoadBudget{d})\n" + guard) for d in defaults]
        scripts += [("script-cmdletbinding-empty-param", "[CmdletBinding()]\nparam()\n" + guard),
                    ("adversary-A2-requires-version", "#Requires -Version 99.0\n" + guard),
                    ("requires-module", "#Requires -Modules NoSuchModuleAnywhere\n" + guard),
                    ("requires-edition", "#Requires -PSEdition Desktop\n" + guard),
                    ("using-namespace", "using namespace System.Text\n" + guard),
                    ("using-module", "using module NoSuchModuleAnywhere\n" + guard),
                    ("class-of-an-unknown-type", "class GateHelper { [NoSuchTypeAnywhere]$Value }\n" + guard),
                    ("class", "class GateHelper { [int]$Value }\n" + guard),
                    ("plain-comment", "# Requires -Version 99.0 (prose, not a directive)\n" + guard),
                    # r16, adversary r16 pass A1 on 49b39df0 (and r15 pass A3 on 600d8ea2), its own input and its class: top-level code that stops the load
                    ("adversary-r16-A1-top-level-return", "return\n" + guard),
                    ("top-level-return-in-a-block", "if ($true) { return }\n" + guard),
                    ("top-level-throw-after-the-guard", guard + "throw 'gate script stops here'\n"),
                    ("top-level-exit", "exit 3\n" + guard),
                    ("top-level-break", "break\n" + guard),
                    ("top-level-divide-by-zero", "$script:GateRatio = 1 / 0\n" + guard),
                    ("top-level-command", "Write-Output 'loaded'\n" + guard),
                    ("top-level-remove-guard", guard + "Remove-Item function:Test-GuiSmokeParentEnvironment\n"),
                    ("top-level-read-only-variable", "$script:PID = 1\n" + guard),
                    ("top-level-environment-write", "$env:MLVAPP_GATE_LOADED = '1'\n" + guard),
                    ("top-level-trap", "trap { continue }\n" + guard),
                    ("top-level-string-minus-number", "$script:GateValue = 'a' - 1\n" + guard),
                    # r16, adversary r16 pass A1 on 6d097faf, its own input and its class: decimal arithmetic that overflows at load
                    ("adversary-r16-6d097faf-A1-decimal-overflow", "$script:GateLoadBudget = 79228162514264337593543950335d + 1d\n" + guard),
                    ("decimal-multiply-overflow", "$script:GateLoadBudget = 79228162514264337593543950335d * 2d\n" + guard),
                    ("decimal-minus-overflow", "$script:GateLoadBudget = -79228162514264337593543950335d - 1d\n" + guard),
                    # r17, adversary r17 pass A2 on d03cff86, its own input and its class (r16 advisory A5 on cf62b0fa): a clean block runs after the load
                    ("adversary-r17-d03cff86-A2-clean-block-removes-the-guard", "end {\n" + guard + "}\nclean { Remove-Item -LiteralPath Function:Test-GuiSmokeParentEnvironment }\n"),
                    ("clean-block-divide-by-zero", "end {\n" + guard + "}\nclean { $ignored = 1 / 0 }\n"),
                    ("int-overflow-widens", "$script:GateLoadBudget = 2147483647 + 1\n" + guard),
                    ("long-overflow-widens", "$script:GateLoadBudget = 9223372036854775807 * 2\n" + guard),
                    ("constants-as-the-committed-script-writes-them", "$script:GateFloor = 20.0\n$script:GateLowest = $script:GateFloor\n$script:GateFraction = 1.0 / 30.0\n"
                     "$script:GateExtension = '.' + 'MLV'\n$script:GateNames = @('A', 'B')\n$script:GatePolicy = @{\n    'h' = 'allow'; 'help' = 'allow'\n}\n" + guard),
                    ("committed", (ROOT / "tools" / "profiling" / "gui-smoke-length-gate.ps1").read_bytes().decode("utf-8"))]
        # r20 (hosted CI on the merge of e3d55d8b with master): master's gate builds constants as [regex]::new('<pattern>', <RegexOptions member>), which the
        # check refused although PowerShell loads it. Generated: every (type spelling, pattern, options) below, plus the calls that only look like it.
        option_type = "[System.Text.RegularExpressions.RegexOptions]::"
        patterns = {"plain": "'^[0-9]+(?:\\.[0-9])? fps$'", "look-ahead": "'x=[01](?= |$)'", "quoted-quote": "'it''s \"(a)\"'", "empty": "''", "unclosed-group": "'(a'",
                    "unclosed-class": "'[a'", "bare-quantifier": "'*a'", "reversed-range": "'[z-a]'", "missing-group-reference": "'\\k<none>'"}
        options = {"none-given": "", "culture-invariant": ", " + option_type + "CultureInvariant", "another-case": ", " + option_type + "cultureinvariant",
                   "ecmascript": ", " + option_type + "ECMAScript", "ignore-pattern-whitespace": ", " + option_type + "IgnorePatternWhitespace",
                   "no-such-member": ", " + option_type + "NoSuchOption", "number": ", 512", "huge-number": ", 2147483647", "null": ", $null",
                   "no-such-type": ", [NoSuchOptions]::CultureInvariant", "third-argument": ", " + option_type + "None, 5"}
        scripts += [(f"regex {spelling} {p} {o}", f"$script:GatePattern = [{spelling}]::new({pattern}{option})\n" + guard)
                    for spelling in ("regex", "System.Text.RegularExpressions.Regex") for p, pattern in patterns.items() for o, option in options.items()]
        scripts += [("regex no-argument", "$script:GatePattern = [regex]::new()\n" + guard),
                    ("regex undefined-pattern-variable", "$script:GatePattern = [regex]::new($script:NoSuchGatePattern)\n" + guard),
                    ("regex expandable-pattern", "$script:GatePattern = [regex]::new(\"($env:NO_SUCH_GATE_PATTERN\")\n" + guard),
                    ("regex generic-new", "$script:GatePattern = [regex]::new[int]('a')\n" + guard),
                    ("regex no-such-static", "$script:GatePattern = [regex]::NoSuchMethod('a')\n" + guard),
                    ("regex method-of-a-new-regex", "$script:GatePattern = [regex]::new('a').NoSuchMethod('a')\n" + guard),
                    ("regex other-type-new", "$script:GatePattern = [NoSuchTypeAnywhere]::new('a')\n" + guard),
                    ("regex other-static-call", "$script:GatePattern = [int]::Parse('a')\n" + guard),
                    ("regex in-an-array", "$script:GatePatterns = @([regex]::new('a'), [regex]::new('b', " + option_type + "Multiline))\n" + guard),
                    ("regex bad-pattern-in-an-array", "$script:GatePatterns = @([regex]::new('a'), [regex]::new('(b'))\n" + guard)]
        payloads =[{"b64": base64.b64encode(text.encode("utf-8")).decode("ascii")} for _, text in scripts]
        # r17 (adversary r16 pass A1 on cf62b0fa): the value rule of a top-level assignment is its own named function, Test-ReferenceFrameGateLoadValue
        functions = ("Get-ReferenceFrameConstantValue,Get-ReferenceFrameNamedType,Test-ReferenceFrameCaptureParameters,Test-ReferenceFrameGateLoadValue,"
                     "Test-ReferenceFrameParentEnvironmentGuard")
        checked = _run_generator_functions(self.tmp, functions, "Test-ReferenceFrameParentEnvironmentGuard", payloads)
        loaded = _run_generator_functions(self.tmp, functions, "GuardLoadOracle", payloads)
        self.assertEqual((len(checked), len(loaded)), (len(scripts), len(scripts)))
        admitted_but_unloadable = [label for (label, _), c, b in zip(scripts, checked, loaded) if c["ok"] and not b["bound"]]
        self.maxDiff = None
        self.assertEqual(admitted_but_unloadable, [], "the guard check admits gate scripts the off job cannot load or whose guard it cannot call")
        # not vacuous: the oracle loads the ordinary forms and the check admits them, and the oracle refuses some generated scripts
        verdicts = {label: (c["ok"], b["bound"]) for (label, _), c, b in zip(scripts, checked, loaded)}
        for label in ("param-block environment", "param-block environment = $null", "param-block environment = @{}", "function-form environment = $null",
                      "plain-comment", "committed", "constants-as-the-committed-script-writes-them", "regex in-an-array",
                      *(f"regex {spelling} {p} {o}" for spelling in ("regex", "System.Text.RegularExpressions.Regex") for p in ("plain", "look-ahead", "quoted-quote", "empty")
                        for o in ("none-given", "culture-invariant", "another-case"))):
            with self.subTest(control=label):
                self.assertEqual(verdicts[label], (True, True), f"{label}: a gate script the job loads and calls was refused (or the oracle could not load it)")
        self.assertGreater(sum(1 for b in loaded if not b["bound"]), 10, "the oracle refused almost nothing: it cannot tell the check's mistakes")


# HUB-VM-NO-LOCAL-PLAYBACK-1: CaptureScriptGateProfileArgumentTests runs the real capture script against a stand-in exe that is never launched.
# The script refuses on the hub VM (tools/profiling/dual-venue/hub-hosts.json) unless the CI-fixture override is set, so set it for this
# module's own subprocesses only, in the test process, exactly as the sibling playback test modules do.
_HUB_FIXTURE_ENV = "MLVAPP_HUB_PLAYBACK_CI_FIXTURE"
_hub_fixture_env_before = None


def setUpModule() -> None:
    global _hub_fixture_env_before
    _hub_fixture_env_before = os.environ.get(_HUB_FIXTURE_ENV)
    os.environ[_HUB_FIXTURE_ENV] = "CI_FIXTURE_ONLY"


def tearDownModule() -> None:
    holder = _fixture_repo.pop("holder", None)
    _fixture_repo.clear()
    if holder is not None:
        holder.cleanup()   # type: ignore[attr-defined]
    if _hub_fixture_env_before is None:
        os.environ.pop(_HUB_FIXTURE_ENV, None)
    else:
        os.environ[_HUB_FIXTURE_ENV] = _hub_fixture_env_before


if __name__ == "__main__":
    unittest.main()
