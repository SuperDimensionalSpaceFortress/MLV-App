"""VENUE-PLAN-CHECK-HASH-TIMEOUT-1: the lease batch plan check's artifact hash over a slow share.

Bachelor rounds r15/r16 refused three batches LEG_PLAN_REFUSED reason=SHARE_UNREACHABLE "the cached artifacts could not be hashed: no answer in 300 s": one cap over every
staged artifact, hashed with ComputeHash (4 KiB reads) over SMB, and a refusal that named no file. Get-VenueStagedBuildManifest -ArtifactStallSec now streams the hash in
1 MiB reads and ends it once a file stops moving for that long, naming the file (artifactStall); a slow file that keeps moving is never cut by it, and a wrong or missing
artifact is still refused by its typed code. The fake share is a local folder; the slow read is the module's test seam $script:VenueTestArtifactChunkDelayMs (a sleep after
each 1 MiB read), and a stall is that sleep made longer than the deadline.
"""
from __future__ import annotations

import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DV = ROOT / "tools" / "profiling" / "dual-venue"
MODULE = DV / "VenueChain.psm1"
RUNNER = DV / "Invoke-VenueLeaseBatch.ps1"
PWSH = shutil.which("pwsh")
requires_windows_pwsh = unittest.skipIf(PWSH is None or sys.platform != "win32", "needs pwsh on Windows")

SHA = "e" * 40
S12 = SHA[:12]
NAMES = {"exe": f"MLVApp-playback-attr-3-cuda-{S12}.exe", "dll": f"igpu_recon_cuda-playback-attr-3-cuda-{S12}.dll",
         "packageZip": f"MLVApp-playback-attr-3-cuda-{S12}-pkg.zip"}
MANIFEST = f"playback-attr-3-cuda-{S12}-build.json"


@requires_windows_pwsh
class PlanCheckStallTests(unittest.TestCase):
    def setUp(self) -> None:
        self.case = Path(tempfile.mkdtemp(prefix="venue-plan-stall-"))
        self.addCleanup(shutil.rmtree, self.case, True)

    def stage(self, name: str, zip_mib: int = 1, claim_override: dict[str, str] | None = None) -> Path:
        share = self.case / name
        cache = share / "cache"
        cache.mkdir(parents=True)
        sizes = {"packageZip": zip_mib * 1048576 + 17, "exe": 4096 + 3, "dll": 2048 + 5}
        claim = {}
        for k, n in NAMES.items():
            data = bytes((i * 7 + len(k)) % 251 for i in range(sizes[k]))
            (cache / n).write_bytes(data)
            claim[k] = {"name": n, "sha256": hashlib.sha256(data).hexdigest()}
        for k, v in (claim_override or {}).items():
            claim[k]["sha256"] = v
        (cache / MANIFEST).write_text(json.dumps({"sourceCommit": SHA, "dllPairManifestSha256": "d" * 64, "pendingSymbolPresence": True, **claim}), encoding="utf-8")
        return share

    def call(self, share: Path, args: str, chunk_delay_ms: int = 0) -> tuple[dict, float, str]:
        ps = (f"Import-Module '{MODULE}' -Force -DisableNameChecking\n"
              f"& (Get-Module VenueChain) {{ $script:VenueTestArtifactChunkDelayMs = {chunk_delay_ms} }}\n"
              "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
              f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts {args}\n"
              "$o = [ordered]@{ state = [string]$r.state; sha256 = [string]$r.sha256; error = [string]$r.error; artifactProblem = [string]$r.artifactProblem; "
              "artifactStall = [string]$r.artifactStall; unhashed = [bool]$r.artifactsUnhashed; sec = $sw.Elapsed.TotalSeconds }\n"
              "'RESULT=' + (ConvertTo-Json -Compress -InputObject $o)\n"
              "Complete-VenueProcess -ExitCode 0")
        t0 = time.monotonic()
        p = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", ps], capture_output=True, text=True, timeout=180, stdin=subprocess.DEVNULL)
        wall = time.monotonic() - t0
        both = p.stdout + p.stderr
        m = re.search(r"^RESULT=(\{.*\})\s*$", p.stdout, re.M)
        self.assertIsNotNone(m, both)
        return json.loads(m.group(1)), wall, both

    def test_baseline_one_cap_over_all_files_spends_the_whole_cap_and_names_no_file(self) -> None:
        # the old shape, kept as the contrast: with no -ArtifactStallSec a worker that stops answering costs the whole -ArtifactTimeoutSec and the error names no file
        r, _, both = self.call(self.stage("baseline"), "-TimeoutSec 30 -ArtifactTimeoutSec 6 -TestArtifactDelayMs 60000")
        self.assertEqual(r["state"], "UNREACHABLE", both)
        self.assertGreaterEqual(r["sec"], 5.9, both)
        self.assertIn("could not be hashed: no answer in ", r["error"], both)
        self.assertEqual(r["artifactStall"], "", both)

    def test_a_file_that_stops_moving_ends_the_hash_at_the_stall_deadline_and_is_named(self) -> None:
        # RED on master: -ArtifactStallSec does not exist (the plan spent all 300 s and named no file). One 1 MiB read of the package zip, then 60 s with no progress.
        r, _, both = self.call(self.stage("stalled", zip_mib=3), "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 3", chunk_delay_ms=60000)
        self.assertEqual(r["state"], "UNREACHABLE", both)
        self.assertTrue(r["unhashed"], both)
        self.assertLess(r["sec"], 10.0, f"the stall deadline (3 s), not the 120 s cap, ended the hash: {both}")
        self.assertEqual(r["artifactStall"], "packageZip " + NAMES["packageZip"], both)
        self.assertIn("no progress in 3 s on packageZip " + NAMES["packageZip"] + " after 1048576 bytes", r["error"], both)

    def test_a_slow_file_that_keeps_moving_is_hashed_past_the_stall_deadline(self) -> None:
        # 5 MiB of package zip read 1 MiB at a time with 1.2 s between reads: about 6 s in all, twice the 2.5 s stall deadline, never 2.5 s without progress. STAGED and sound.
        r, _, both = self.call(self.stage("slow", zip_mib=5), "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 2.5", chunk_delay_ms=1200)
        self.assertEqual((r["state"], r["artifactProblem"]), ("STAGED", ""), both)
        self.assertGreater(r["sec"], 5.0, f"the hash ran longer than the stall deadline: {both}")

    def test_the_manifest_digest_is_the_manifest_files_own_sha256(self) -> None:
        # the plan compares this to the item's buildManifestSha256 (BUILD_MANIFEST_MISMATCH): it is the manifest's own bytes, hashed in the same streamed read
        share = self.stage("manifest-digest")
        r, _, both = self.call(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 3")
        self.assertEqual(r["state"], "STAGED", both)
        self.assertEqual(r["sha256"], hashlib.sha256((share / "cache" / MANIFEST).read_bytes()).hexdigest(), both)

    def test_a_wrong_size_or_wrong_digest_artifact_is_still_refused_by_its_typed_code(self) -> None:
        # a truncated exe (a size mismatch) and a dll whose claim is another digest: BUILD_ARTIFACT_MISMATCH naming the file, with the stall deadline on
        share = self.stage("mismatch", claim_override={"dll": "0" * 64})
        exe = share / "cache" / NAMES["exe"]
        exe.write_bytes(exe.read_bytes()[:-1])
        r, _, both = self.call(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 3")
        self.assertEqual(r["state"], "STAGED", both)
        self.assertTrue(r["artifactProblem"].startswith("BUILD_ARTIFACT_MISMATCH "), both)
        self.assertIn("exe " + NAMES["exe"] + " hashes to", r["artifactProblem"], both)
        self.assertIn("dll " + NAMES["dll"] + " hashes to", r["artifactProblem"], both)

    def run_ps(self, body: str) -> str:
        ps = f"Import-Module '{MODULE}' -Force -DisableNameChecking\n{body}\nComplete-VenueProcess -ExitCode 0"
        p = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", ps], capture_output=True, text=True, timeout=180, stdin=subprocess.DEVNULL)
        return p.stdout + p.stderr

    def test_r1_a1_an_expired_stall_deadline_is_final_even_when_the_worker_answered_by_the_last_look(self) -> None:
        # adversary-d63c4843.json A1, its input verbatim: the waiter is descheduled 2 s (past the 1 s deadline) and the worker, which never stamps, answered at 1.5 s.
        # RED on d63c4843: answered=True (the stall was seen, then the answer acted on).
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 2000 }\n"
            "$clock = [Diagnostics.Stopwatch]::StartNew()\n"
            "$p = [hashtable]::Synchronized(@{ clock = $clock; atSec = 0.0; file = 'packageZip example-pkg.zip'; bytes = [int64]1048576; stallSec = 1.0; stalledOn = ''; finished = $false })\n"
            "$r = & (Get-Module VenueChain) { param($c, $p) Invoke-VenueBoundedRead -ScriptText 'param($p) [Threading.Thread]::Sleep(1500)' -Argument $p -TimeoutSec 10 -Clock $c -EndSec 10 -Progress $p -StallSec 1 } $clock $p\n"
            "'ANSWERED=' + $r.answered + ' ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=False ON=[packageZip example-pkg.zip]", out, out)

    def test_r1_a1_a_stall_the_worker_moved_past_while_the_waiter_was_away_is_still_seen(self) -> None:
        # the sibling the finding names: progress stamps overwrote the expired interval before the waiter looked. The real worker reads 1 MiB of package zip, then 1.5 s of
        # nothing (deadline 1 s), then moves on and finishes; the waiter was descheduled 5 s across all of it. RED on d63c4843: STAGED. Now the worker's own record is sticky.
        share = self.stage("sticky", zip_mib=1)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestArtifactChunkDelayMs = 1500 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    def test_r2_a1_a_worker_that_finished_is_judged_on_its_result_not_on_the_age_of_its_last_stamp(self) -> None:
        # adversary-4b4bf595.json A1, on the waiter: the worker stamps once and says finished at once; the waiter is descheduled after BeginInvoke until 2.5 s, past the
        # 1 s stall interval. No interval expired while the worker was unfinished, so the answer is acted on. RED on 4b4bf595: ANSWERED=False (the finished stamp was aged).
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 2500 }\n"
            "$clock = [Diagnostics.Stopwatch]::StartNew()\n"
            "$p = [hashtable]::Synchronized(@{ clock = $clock; atSec = 0.0; file = ''; bytes = [int64]0; stallSec = 1.0; stalledOn = ''; finished = $false })\n"
            "$s = 'param($p) $p.file = ''manifest x-build.json''; $p.atSec = $p.clock.Elapsed.TotalSeconds; $p.finished = $true; ''ok'''\n"
            "$r = & (Get-Module VenueChain) { param($c, $p, $s) Invoke-VenueBoundedRead -ScriptText $s -Argument $p -TimeoutSec 10 -Clock $c -EndSec 10 -Progress $p -StallSec 1 } $clock $p $s\n"
            "'ANSWERED=' + $r.answered + ' VALUE=[' + ($r.value -join ',') + '] ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=True VALUE=[ok] ON=[]", out, out)

    def test_r2_a1_the_finding_input_a_healthy_hash_the_waiter_first_sees_after_the_stall_interval_is_staged(self) -> None:
        # adversary-4b4bf595.json A1 input through the real worker: the healthy fixture, -TimeoutSec 30 -ArtifactTimeoutSec 300; the hash of 1 MiB + a few KiB ends well under
        # a second, and the waiter is descheduled after BeginInvoke past the stall interval (scaled: -ArtifactStallSec 4, 7 s away, for the finding's 60 s and 61 s).
        # RED on 4b4bf595: UNREACHABLE with artifactStall naming the manifest (a valid plan refused SHARE_UNREACHABLE at Invoke-VenueLeaseBatch.ps1:1778).
        share = self.stage("healthy", zip_mib=1)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 7000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 4\n"
            "'STATE=' + $r.state + ' PROBLEM=[' + $r.artifactProblem + '] STALL=[' + $r.artifactStall + '] SHA=' + $r.sha256")
        self.assertIn("STATE=STAGED PROBLEM=[] STALL=[] SHA=" + hashlib.sha256((share / "cache" / MANIFEST).read_bytes()).hexdigest(), out, out)

    def test_r2_a1_a_worker_that_had_a_real_gap_and_then_finished_is_still_stalled(self) -> None:
        # the control for the fix: finished never clears the worker's own sticky record. It records a 1.5 s gap (deadline 1 s) as stalledOn and THEN says finished;
        # the waiter, away 2.5 s, still refuses it naming that file. GREEN on 4b4bf595 and after the fix.
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 2500 }\n"
            "$clock = [Diagnostics.Stopwatch]::StartNew()\n"
            "$p = [hashtable]::Synchronized(@{ clock = $clock; atSec = 0.0; file = 'exe a.exe'; bytes = [int64]0; stallSec = 1.0; stalledOn = ''; finished = $false })\n"
            "$s = 'param($p) $p.stalledOn = ''exe a.exe''; $p.atSec = $p.clock.Elapsed.TotalSeconds; $p.finished = $true; ''ok'''\n"
            "$r = & (Get-Module VenueChain) { param($c, $p, $s) Invoke-VenueBoundedRead -ScriptText $s -Argument $p -TimeoutSec 10 -Clock $c -EndSec 10 -Progress $p -StallSec 1 } $clock $p $s\n"
            "'ANSWERED=' + $r.answered + ' ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=False ON=[exe a.exe]", out, out)

    def test_a_missing_artifact_is_still_refused_missing(self) -> None:
        share = self.stage("missing")
        (share / "cache" / NAMES["dll"]).unlink()
        r, _, both = self.call(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 3")
        self.assertEqual(r["state"], "STAGED", both)
        self.assertTrue(r["artifactProblem"].startswith("BUILD_ARTIFACT_MISSING "), both)
        self.assertIn("dll " + NAMES["dll"], r["artifactProblem"], both)


class PlanCheckWiringTests(unittest.TestCase):
    def test_the_plan_check_passes_the_stall_deadline_and_its_refusal_names_the_stalled_file(self) -> None:
        text = RUNNER.read_text(encoding="utf-8")
        self.assertIn("-ArtifactStallSec 60 -TimeoutSec 30 -VerifyArtifacts -ArtifactTimeoutSec 300 }", text)
        # the token and exit stay SHARE_UNREACHABLE; the file is an added field
        self.assertRegex(text, r"Stop-PlanRefused 'SHARE_UNREACHABLE' \$it\.item \"[^\n]*\$\(\$st\.error\)\$\(if \(\$st\.artifactStall\) \{ ' stalled=' \+")


if __name__ == "__main__":
    unittest.main()
