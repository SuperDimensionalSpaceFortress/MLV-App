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

# r7 (hub ruling: the progress state is replaced): the progress a test hands Invoke-VenueBoundedRead is New-VenueHashProgress's (an immutable snapshot published with
# Interlocked.Exchange), and a test worker publishes with PUB: copy the current snapshot, set fields, one Exchange, then the tick's Increment (its single writer).
PUB = ("function Pub($p, [hashtable]$h) { $s = $p.readRef.Invoke($p.snap); $d = [Collections.Generic.Dictionary[string, object]]::new(); "
       "foreach ($k in $s.Keys) { $d[[string]$k] = $s[$k] }; foreach ($k in $h.Keys) { $d[[string]$k] = $h[$k] }; $d['seq'] = [int64]$s['seq'] + 1; "
       "[void]$p.exchange.Invoke($p.snap, [Collections.ObjectModel.ReadOnlyDictionary[string, object]]::new($d)); [void]$p.increment.Invoke($p.tick) }")


def progress(file: str, stall: float, end: float, bytes_: int = 0, typed: str = "@()") -> str:
    # the PowerShell that makes $p on a fresh $clock (the record's clock, as the plan check's call clock is)
    return ("$clock = [Diagnostics.Stopwatch]::StartNew()\n"
            f"$p = & (Get-Module VenueChain) {{ param($c) New-VenueHashProgress -Clock $c -StallSec {stall} -EndSec {end} -File '{file}' -Bytes {bytes_} -Typed {typed} }} $clock\n")


def worker(body: str) -> str:
    # a test worker script as $s (a here-string): param($p), PUB, then body
    return "$s = @'\nparam($p)\n" + PUB + "\n" + body + "\n'@\n"


def bounded(timeout: float, end: str, stall: float) -> str:
    return (f"$r = & (Get-Module VenueChain) {{ param($c, $p, $s, $end) Invoke-VenueBoundedRead -ScriptText $s -Argument $p -TimeoutSec {timeout} -Clock $c -EndSec $end "
            f"-Progress $p -StallSec {stall} }} $clock $p $s {end}\n")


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
            + progress("packageZip example-pkg.zip", 1, 10, 1048576) + worker("[Threading.Thread]::Sleep(1500)") + bounded(10, "10", 1) +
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
            + progress("", 1, 10) + worker("Pub $p @{ file = 'manifest x-build.json'; atSec = $p.clock.Elapsed.TotalSeconds; finished = $true }; 'ok'") + bounded(10, "10", 1) +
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
            + progress("exe a.exe", 1, 10)
            + worker("$t = $p.clock.Elapsed.TotalSeconds; Pub $p @{ stalled = $true; stalledOn = 'exe a.exe'; stallAtSec = $t; atSec = $t; finished = $true }; 'ok'") + bounded(10, "10", 1) +
            "'ANSWERED=' + $r.answered + ' ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=False ON=[exe a.exe]", out, out)

    # ---- r2 pass 3 (adversary-a9bd88ea.json), each RED on a9bd88ea ----

    def test_r2_p3_a1_a2_once_a_stall_is_latched_the_worker_opens_no_further_file(self) -> None:
        # A1/A2: the waiter latches the stall (1 s, live) while the worker sleeps 1.5 s after the zip's first 1 MiB read; the worker's next publication sees it and stops:
        # no exe, dll or manifest is opened after it. RED on a9bd88ea: the worker carried on (and no open was logged there).
        share = self.stage("latched", zip_mib=3)
        out = self.run_ps(
            "$log = [Collections.ArrayList]::Synchronized([Collections.ArrayList]::new())\n"
            "& (Get-Module VenueChain) { param($l) $script:VenueTestArtifactChunkDelayMs = 1500; $script:VenueTestArtifactOpenLog = $l } $log\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1\n"
            "[Threading.Thread]::Sleep(6000)\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] OPENED=[' + ($log -join ',') + ']'")
        # r2 iteration 2 (adversary-a4712ed4.json A1, its input: the sticky fixture at 1.5 s between reads, deadline 1 s): ONE read of the zip, then no second read is
        # issued once the gap is over the deadline. RED on a4712ed4: the second read was issued and only its return was checked (and reads were not logged there).
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "] OPENED=[packageZip,packageZip:read]", out, out)

    def test_r2_p3_a2_a_caller_descheduled_before_the_launch_does_not_spend_the_progress_deadline(self) -> None:
        # A2 first schedule: the caller pauses 3 s (past the 2 s deadline) after the progress record exists and before BeginInvoke. The progress clock starts at the launch,
        # so the healthy hash is STAGED. RED on a9bd88ea: the worker's first stamp recorded the caller's pause as a stall on packageZip and still did the I/O.
        share = self.stage("prebegin", zip_mib=1)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreBeginDelayMs = 3000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 2\n"
            "'STATE=' + $r.state + ' PROBLEM=[' + $r.artifactProblem + '] STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=STAGED PROBLEM=[] STALL=[]", out, out)

    def test_r2_p3_a3_a_prompt_sharing_violation_keeps_its_cause_when_the_waiter_sees_it_late(self) -> None:
        # A3: the exe is held FileShare.None; its open throws at once; the waiter first looks 3 s later (deadline 1 s). The error is the sharing violation, no stall is
        # named. RED on a9bd88ea: the throw skipped finished, the aged exe stamp was read as a stall.
        share = self.stage("sharing", zip_mib=1)
        exe = share / "cache" / NAMES["exe"]
        out = self.run_ps(
            f"$h = [IO.File]::Open('{exe}', [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None)\n"
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 3000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1\n"
            "$h.Dispose()\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] ERR=' + $r.error")
        self.assertIn("STATE=UNREACHABLE STALL=[] ERR=the cached artifacts could not be hashed: ", out, out)
        self.assertIn("being used by another process", out, out)

    def test_r2_p3_a4_the_stall_names_the_bytes_read_of_that_file_when_it_stalled(self) -> None:
        # A4: zip 1 MiB + 17 bytes, 1.5 s after each read (deadline 1 s), the waiter away 6 s: the zip stalled after 1048576 bytes. RED on a9bd88ea: the error printed the
        # shared counter after later files reset and refilled it.
        share = self.stage("bytes", zip_mib=1)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 6000; $script:VenueTestArtifactChunkDelayMs = 1500 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1\n"
            "'STATE=' + $r.state + ' ERR=' + $r.error")
        self.assertIn("no progress in 1 s on packageZip " + NAMES["packageZip"] + " after 1048576 bytes of it", out, out)

    def test_r2_p3_a5_an_artifact_found_missing_before_a_later_stall_keeps_its_typed_refusal(self) -> None:
        # A5: the package zip is absent (MISSING at once), then the exe's reads are 1.5 s apart (deadline 1 s). BUILD_ARTIFACT_MISSING names the zip. RED on a9bd88ea:
        # UNREACHABLE naming only the exe stall.
        share = self.stage("missing-then-stall", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        r, _, both = self.call(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1", chunk_delay_ms=1500)
        self.assertEqual(r["state"], "STAGED", both)
        self.assertTrue(r["artifactProblem"].startswith("BUILD_ARTIFACT_MISSING "), both)
        self.assertIn("packageZip " + NAMES["packageZip"], r["artifactProblem"], both)

    def test_r2_p3_a8_a_finished_flag_that_is_not_a_real_boolean_is_not_finished(self) -> None:
        # A8 (minor), its input verbatim: finished='false' (a string), a worker that never stamps and answers at 1.5 s, deadline 1 s. RED on a9bd88ea: answered.
        # r7: the string is published in a snapshot (Pub keeps the stamp), and only a real [bool] $true is finished
        out = self.run_ps(
            progress("exe a.exe", 1, 10) + worker("Pub $p @{ finished = 'false' }; [Threading.Thread]::Sleep(1500); 'ok'") + bounded(10, "10", 1) +
            "'ANSWERED=' + $r.answered + ' ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=False ON=[exe a.exe]", out, out)

    # ---- r3 (adversary-a5eb5b23.json A3/A5), each RED on a5eb5b23 ----

    def test_r3_a3_a_held_progress_lock_never_holds_the_waiter_past_its_end(self) -> None:
        # A3: another thread holds the progress record's lock from before the call until long after its end (2 s). The waiter only ever TRIES the lock (TryEnter(0)),
        # so it returns at its end, never after a blocking Enter (pre-launch), a 1000 ms try (post-launch) or a 250 ms try (after the loop).
        # RED on a5eb5b23: the pre-launch blocking Enter never returned (the holder never lets go), and the run hit the 180 s subprocess timeout.
        # r7: the progress state has no lock any more; the holder now takes the Monitor of the progress, its three boxes and the current snapshot, so a waiter that took
        # any lock on them would wait here past its end
        out = self.run_ps(
            progress("exe a.exe", 30, 10) +
            "$e = [Threading.ManualResetEventSlim]::new($false)\n"
            "$h = [powershell]::Create(); [void]$h.AddScript('param($p, $e) foreach ($o in @($p, $p.snap, $p.tick, $p.stop, $p.readRef.Invoke($p.snap))) { [Threading.Monitor]::Enter($o) }; $e.Set(); [Threading.Thread]::Sleep(20000)').AddArgument($p).AddArgument($e); $ha = $h.BeginInvoke()\n"
            "[void]$e.Wait(10000)\n"
            "$end = $clock.Elapsed.TotalSeconds + 2.0\n"
            "$r = & (Get-Module VenueChain) { param($c, $p, $end) Invoke-VenueBoundedRead -ScriptText 'param($p) [Threading.Thread]::Sleep(15000)' -Argument $p -TimeoutSec 10 -Clock $c -EndSec $end -Progress $p -StallSec 30 } $clock $p $end\n"
            "$over = $clock.Elapsed.TotalSeconds - $end\n"
            "'ANSWERED=' + $r.answered + ' OVER=' + $over.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture)")
        m = re.search(r"ANSWERED=False OVER=(-?[0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 0.2, f"the waiter ran past its end waiting on a held lock: {out}")

    def test_r3_a5_an_end_that_passed_first_is_the_refusal_never_a_later_stall_the_waiter_sees(self) -> None:
        # A5, the waiter's latch: hash end 2 s, stall bound 3 s (so the end always expires first), one 1 MiB zip read and then 6 s with no progress; the waiter is away
        # 5 s, past both. The end is judged first and no stall is latched after it: a plain no-answer refusal naming no file.
        # RED on a5eb5b23: the later stall won and the refusal named stalled=packageZip.
        share = self.stage("end-first-waiter", zip_mib=3)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestArtifactChunkDelayMs = 6000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 2 -ArtifactStallSec 3\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] ERR=' + $r.error")
        self.assertIn("STATE=UNREACHABLE STALL=[] ERR=the cached artifacts could not be hashed: no answer in ", out, out)

    def test_r3_a5_the_worker_latches_no_stall_once_the_end_has_passed(self) -> None:
        # A5, the worker's latch: the same schedule, but the worker resumes (4 s after its read, past the 2 s end) before the waiter (away 8 s) looks. The worker sees
        # the end passed, latches nothing and stops; its late answer is never acted on.
        # RED on a5eb5b23: the worker latched the 4 s gap as a stall after the end and the refusal named stalled=packageZip.
        share = self.stage("end-first-worker", zip_mib=3)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 8000; $script:VenueTestArtifactChunkDelayMs = 4000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 2 -ArtifactStallSec 3\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] ERR=' + $r.error")
        self.assertIn("STATE=UNREACHABLE STALL=[] ERR=the cached artifacts could not be hashed: ", out, out)
        self.assertIn("is never acted on", out, out)

    def test_r3_a5_control_a_stall_that_expired_before_the_end_is_still_the_stall(self) -> None:
        # the control: stall bound 1 s, hash end 30 s, 6 s with no progress after the first read and the waiter away 3 s. The stall expired first and is named.
        # GREEN on a5eb5b23 and after the fix.
        share = self.stage("stall-first", zip_mib=3)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 3000; $script:VenueTestArtifactChunkDelayMs = 6000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 30 -ArtifactStallSec 1\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    # ---- r3 pass 6 (adversary-739331e3.json A1/A2), each RED on 739331e3 ----

    def test_r3_p6_a1_a_worker_paused_after_its_launch_past_the_stall_bound_is_a_stall(self) -> None:
        # A1, its input verbatim: the healthy fixture, the worker paused 3 s after its launch (-TestArtifactDelayMs 3000) and the waiter away 5 s, stall bound 1 s. The
        # waiter stamped the launch, so the worker's first publication judges the gap since that stamp (a thread pause is a stall). RED on 739331e3: the first
        # publication skipped the gap check and overwrote the launch stamp, and the plan was STAGED.
        share = self.stage("launch-gap", zip_mib=1)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 5000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1 -TestArtifactDelayMs 3000\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    def test_r3_p6_a2_a_typed_refusal_kept_on_a_stall_still_names_the_file_that_stalled(self) -> None:
        # A2, its input: the package zip absent (MISSING at once), then the exe's reads 1.5 s apart (stall bound 1 s). BUILD_ARTIFACT_MISSING is kept and artifactStall
        # names the exe. RED on 739331e3: the typed branch dropped the stall, so the plan omitted stalled=exe:<name>.
        share = self.stage("missing-then-stall-named", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        r, _, both = self.call(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1", chunk_delay_ms=1500)
        self.assertEqual(r["state"], "STAGED", both)
        self.assertTrue(r["artifactProblem"].startswith("BUILD_ARTIFACT_MISSING "), both)
        self.assertEqual(r["artifactStall"], "exe " + NAMES["exe"], both)

    # ---- r3 pass 7 (adversary-aad8eb66.json A1/A2), each RED on aad8eb66 (plus the test-only output capture seam) ----

    def test_r3_p7_a1_a_stall_never_waits_on_the_workers_output_lock(self) -> None:
        # A1: a paused producer holds the worker output collection's lock (as one paused inside its add does) from just after the launch for 12 s; the worker never
        # stamps, so the 1 s stall is latched at about 1 s. The stall's typed results come from the progress record (TryEnter(0)), never a blocking ReadAll.
        # RED on aad8eb66: the stall path's ReadAll waited for the holder (about 12 s).
        out = self.run_ps(
            "$cap = [hashtable]::Synchronized(@{ out = $null })\n"
            "& (Get-Module VenueChain) { param($c) $script:VenueTestOutputCapture = $c } $cap\n"
            "$h = [powershell]::Create(); [void]$h.AddScript('param($cap) while ($null -eq $cap.out) { [Threading.Thread]::Sleep(5) }; $s = ([Collections.ICollection]$cap.out).SyncRoot; [Threading.Monitor]::Enter($s); [Threading.Thread]::Sleep(12000); [Threading.Monitor]::Exit($s)').AddArgument($cap); $ha = $h.BeginInvoke()\n"
            + progress("exe a.exe", 1, 10) +
            "$r = & (Get-Module VenueChain) { param($c, $p) Invoke-VenueBoundedRead -ScriptText 'param($p) [Threading.Thread]::Sleep(15000)' -Argument $p -TimeoutSec 10 -Clock $c -EndSec 10 -Progress $p -StallSec 1 } $clock $p\n"
            "'ANSWERED=' + $r.answered + ' ON=[' + $r.stalledOn + '] SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture)")
        m = re.search(r"ANSWERED=False ON=\[exe a\.exe\] SEC=([0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 4.0, f"the stall waited on the worker's output lock: {out}")

    def test_r3_p7_a2_a_stall_latched_before_the_first_file_stamp_names_the_first_file(self) -> None:
        # A2, its input verbatim: the healthy fixture, the worker paused 3 s after its launch, the waiter NOT paused (stall bound 1 s): the waiter latches before the
        # worker's first stamp. The record starts on the first file, so the stall names it. RED on aad8eb66: the latch copied the empty file field (STALL=[]).
        share = self.stage("launch-gap-live", zip_mib=1)
        out = self.run_ps(
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1 -TestArtifactDelayMs 3000\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    # ---- r3 pass 8 (adversary-bad58bdd.json A1/A2), each RED on bad58bdd ----

    def test_r3_p8_a1_typed_results_are_taken_with_the_latch_not_by_a_later_lock_try(self) -> None:
        # A1: the worker records a MISSING, then (never stamping) waits for the waiter's 1 s latch and grabs the record's lock the moment the waiter lets go, holding
        # it 10 s. The typed results are copied under the lock that latched, so the stall keeps them. RED on bad58bdd: the second TryEnter(0) missed (PARTIAL=[]).
        # r7: the worker publishes the MISSING (without a stamp, as a typed check does) and then parks 10 s, publishing nothing; the stall's typed results are the ones
        # in the snapshot that carried it, so no later read can lose them
        out = self.run_ps(
            progress("exe a.exe", 1, 20) + worker("Pub $p @{ typed = [string[]]@('MISSING:packageZip:z.zip') }; [Threading.Thread]::Sleep(10000)") + bounded(20, "20", 1) +
            "'STALLED=' + [bool]$r.stalled + ' PARTIAL=[' + (@($r.partial) -join ',') + ']'")
        self.assertIn("STALLED=True PARTIAL=[MISSING:packageZip:z.zip]", out, out)

    def test_r3_p8_a2_a_worker_parked_holding_the_record_lock_is_still_judged_by_its_age(self) -> None:
        # A2: the worker takes the record's lock at once and holds it 10 s without stamping (paused inside a publication); stall bound 1 s, end 6 s. The waiter judges
        # the age it observes from an unlocked read and refuses at the stall bound, naming the file. RED on bad58bdd: every slice missed the lock and the wait ran to
        # the end as a plain no-answer (no stall named).
        # r7: the worker parks 10 s holding the Monitor of the progress and of its snapshot box (a worker paused anywhere); stall bound 1 s, end 6 s
        out = self.run_ps(
            progress("exe a.exe", 1, 6) + worker("[Threading.Monitor]::Enter($p); [Threading.Monitor]::Enter($p.snap); [Threading.Thread]::Sleep(10000)") + bounded(20, "6", 1) +
            "'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture)")
        m = re.search(r"STALLED=True ON=\[exe a\.exe\] SEC=([0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 4.0, out)

    # ---- r5 (adversary-3a21a870.json A1): a typed result published before a stall, with the worker parked HOLDING the record lock ----

    def test_r5_a1_typed_results_survive_a_worker_parked_holding_the_record_lock(self) -> None:
        # A1 at the waiter: the record already holds a published MISSING (the worker's immutable string[] snapshot), and the worker takes the record's lock and holds it
        # 10 s without stamping (parked inside a publication); stall bound 1 s. Every TryEnter(0) misses, so the stall is judged from the unlocked age, and the typed
        # snapshot is read with no lock. RED on 3a21a870: the held-lock branch kept no typed result and the later TryEnter missed too (PARTIAL=[]).
        out = self.run_ps(
            progress("exe a.exe", 1, 20, typed="@('MISSING:packageZip:z.zip')") + worker("[Threading.Monitor]::Enter($p.snap); [Threading.Thread]::Sleep(10000)") + bounded(20, "20", 1) +
            "'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] PARTIAL=[' + (@($r.partial) -join ',') + '] SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture)")
        m = re.search(r"STALLED=True ON=\[exe a\.exe\] PARTIAL=\[MISSING:packageZip:z\.zip\] SEC=([0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 4.0, out)

    def park(self, share: Path, park_ms: int) -> dict:
        # the finding's schedule through the REAL worker: the test seam parks it right after Monitor.Enter in its first check-only publication on the exe (the
        # pre-lookup check), holding the record lock park_ms; stall bound 1 s (the finding's 60 s scaled), end 30 s / 300 s as the plan check passes them
        out = self.run_ps(
            f"& (Get-Module VenueChain) {{ $script:VenueTestPubParkFile = 'exe'; $script:VenueTestPubParkMs = {park_ms} }}\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1\n"
            "$o = [ordered]@{ state = [string]$r.state; artifactProblem = [string]$r.artifactProblem; artifactStall = [string]$r.artifactStall; unhashed = [bool]$r.artifactsUnhashed; error = [string]$r.error }\n"
            "'RESULT=' + (ConvertTo-Json -Compress -InputObject $o)")
        m = re.search(r"^RESULT=(\{.*\})\s*$", out, re.M)
        self.assertIsNotNone(m, out)
        r = json.loads(m.group(1))
        r["out"] = out
        return r

    def test_r5_a1_a_missing_found_before_a_worker_parked_holding_the_lock_keeps_its_typed_refusal(self) -> None:
        # A1, its input: the package zip absent (MISSING published), the exe's file-start stamp done, then the worker parked 6 s holding the record lock in the exe's
        # pre-lookup publication. BUILD_ARTIFACT_MISSING names the zip and the stall names the exe. RED on 3a21a870: UNREACHABLE (artifactsUnhashed, SHARE_UNREACHABLE).
        share = self.stage("a1-missing-parked", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        r = self.park(share, 6000)
        self.assertEqual((r["state"], r["unhashed"]), ("STAGED", False), r["out"])
        self.assertTrue(r["artifactProblem"].startswith("BUILD_ARTIFACT_MISSING "), r["out"])
        self.assertIn("packageZip " + NAMES["packageZip"], r["artifactProblem"], r["out"])
        self.assertEqual(r["artifactStall"], "exe " + NAMES["exe"], r["out"])

    def test_r5_a1_a_mismatch_found_before_a_worker_parked_holding_the_lock_keeps_its_typed_refusal(self) -> None:
        # A1's MISMATCH sibling: the zip present but claimed as another digest, then the same park. BUILD_ARTIFACT_MISMATCH names the zip. RED on 3a21a870: UNREACHABLE.
        share = self.stage("a1-mismatch-parked", zip_mib=1, claim_override={"packageZip": "0" * 64})
        r = self.park(share, 6000)
        self.assertEqual((r["state"], r["unhashed"]), ("STAGED", False), r["out"])
        self.assertTrue(r["artifactProblem"].startswith("BUILD_ARTIFACT_MISMATCH "), r["out"])
        self.assertIn("packageZip " + NAMES["packageZip"] + " hashes to", r["artifactProblem"], r["out"])
        self.assertEqual(r["artifactStall"], "exe " + NAMES["exe"], r["out"])

    def test_r5_a1_control_a_parked_worker_with_no_typed_result_is_still_unreachable(self) -> None:
        # the control: every artifact sound, the same park on the exe. Nothing typed was found before the stall, so it stays UNREACHABLE naming the exe.
        r = self.park(self.stage("a1-clean-parked", zip_mib=1), 6000)
        self.assertEqual((r["state"], r["unhashed"], r["artifactStall"]), ("UNREACHABLE", True, "exe " + NAMES["exe"]), r["out"])

    # ---- r5 fix iteration 1 (adversary-fa751c00.json A1/A2/A3) ----

    def test_r5_i1_a1_a_held_lock_stall_names_one_publications_file_and_bytes(self) -> None:
        # A1: the worker is parked holding the lock inside the exe's file-start publication, after it wrote the exe's name and before it reset the byte count; its last
        # WHOLE publication (the view) is the zip's EOF stamp. Stall bound 1 s. The refusal names that one publication: the zip and its bytes, never the exe's name with
        # the zip's count. RED on fa751c00: "on exe a.exe after 1048593 bytes" (three separate field reads).
        # r7: the snapshot IS one publication (immutable), so a stall names its file and bytes together; the worker parks 10 s publishing nothing
        out = self.run_ps(
            progress("packageZip z.zip", 1, 20, 1048593) + worker("[Threading.Thread]::Sleep(10000)") + bounded(20, "20", 1) +
            "'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] ERR=' + $r.error")
        self.assertIn("STALLED=True ON=[packageZip z.zip] ERR=no progress in 1 s on packageZip z.zip after 1048593 bytes of it", out, out)

    def test_r5_i1_a2_a_caller_descheduled_after_the_launch_never_erases_the_workers_gap(self) -> None:
        # A2, scaled (60 s -> 1 s): BeginInvoke returns, the caller is descheduled 3 s before its launch stamp, and the worker's first publication comes at 3.5 s; the
        # fixture then hashes promptly. The interval runs from the launch, so the 3.5 s gap is a stall on the first file. RED on fa751c00: the late stamp moved the
        # interval's start to 3 s, the worker measured 0.5 s, and the plan was STAGED (the seam is new in this iteration; on fa751c00 it does nothing and STAGED stands).
        share = self.stage("a2-post-begin", zip_mib=1)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPostBeginDelayMs = 3000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1 -TestArtifactDelayMs 3500\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    def test_r5_i2_a1_a_worker_that_publishes_first_while_the_caller_is_away_still_has_its_launch_gap_judged(self) -> None:
        # adversary-335614bc.json A1, its input: the caller descheduled 3 s right after BeginInvoke, the worker paused 1.5 s after its launch (stall bound 1 s) and then
        # hashing the healthy fixture promptly, all before the caller resumes. The launch is stamped before BeginInvoke, so the worker's first publication judges the
        # 1.5 s gap: a stall on the first file. RED on 335614bc: launchStamped was unset at that publication, the gap was skipped, the hash finished and was STAGED.
        share = self.stage("i2-first-pub-unjudged", zip_mib=1)
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPostBeginDelayMs = 3000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1 -TestArtifactDelayMs 1500\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    def test_r5_i1_a3_no_open_is_issued_once_the_progress_gap_has_expired(self) -> None:
        # A3: the worker is parked 3 s (stall bound 1 s, hash end 300 s) at its second check-only publication on the exe, which is now the pre-OPEN check; it resumes,
        # measures the gap and stops: the exe is never opened. RED on fa751c00: there was no pre-open check, so the second check-only publication was the first
        # pre-read one, after the open (the exe was opened after the expired gap).
        share = self.stage("a3-pre-open", zip_mib=1)
        out = self.run_ps(
            "$log = [Collections.ArrayList]::Synchronized([Collections.ArrayList]::new())\n"
            "& (Get-Module VenueChain) { param($l) $script:VenueTestArtifactOpenLog = $l; $script:VenueTestPubParkFile = 'exe'; $script:VenueTestPubParkMs = 3000; $script:VenueTestPubParkNth = 2 } $log\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1\n"
            "[Threading.Thread]::Sleep(5000)\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] OPENED=[' + ($log -join ',') + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[exe " + NAMES["exe"] + "]", out, out)
        self.assertNotIn(",exe", out, out)

    # ---- r7 (hub ruling: the progress state replaced; pass 12, adversary-e09d59a1.json A1-A4), one row each ----

    def test_r7_p12_a1_a_waiter_paused_between_its_clock_sample_and_its_snapshot_read_never_ages_a_stale_snapshot(self) -> None:
        # A1, its input scaled (60 s -> 3 s): stamp 0 at the launch, the worker publishes at 2 s and again at 4 s, then finishes; every gap is 2 s, under the 3 s bound.
        # The waiter samples its clock at ~0 s and is descheduled 3 s before it reads the snapshot (it then reads the 2 s one). The clock comes FIRST, so the age is never
        # over 3 s and the sound read is answered. RED (the e09d59a1 order, the snapshot read before the clock; run as a mutation of this code, r7 log): a 3.05 s age, refused.
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestWaiterJudgeDelayMs = 3000 }\n"
            + progress("packageZip z.zip", 3, 20)
            + worker("[Threading.Thread]::Sleep(2000); Pub $p @{ atSec = $p.clock.Elapsed.TotalSeconds; bytes = [int64]1048576 }; [Threading.Thread]::Sleep(2000); "
                     "Pub $p @{ atSec = $p.clock.Elapsed.TotalSeconds; finished = $true }; 'ok'") + bounded(20, "20", 3) +
            "'ANSWERED=' + $r.answered + ' VALUE=[' + ($r.value -join ',') + '] ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=True VALUE=[ok] ON=[]", out, out)

    def test_r7_p12_a2_a_worker_parked_mid_publish_never_delays_the_waiter_past_either_deadline(self) -> None:
        # A2, scaled (60 s -> 1 s, 300 s -> 6 s): the worker is parked 10 s INSIDE a publication (after its Exchange, before its Increment), holding the Monitor of the
        # progress, of all three boxes and of the snapshot it published, as a writer descheduled mid-publish. The waiter takes no lock and reads one reference, so it
        # refuses at the stall bound naming the file, long before the 6 s end. RED on e09d59a1 (red-a2-a3-e09d59a1.out.txt): its waiter's unlocked read of the
        # synchronized Hashtable spun on the parked setter's writer flag until the writer resumed (10.1 s, past the 6 s end, no stall named).
        out = self.run_ps(
            progress("exe a.exe", 1, 6)
            + worker("$d = [Collections.Generic.Dictionary[string, object]]::new(); $s0 = $p.readRef.Invoke($p.snap); foreach ($k in $s0.Keys) { $d[[string]$k] = $s0[$k] }; "
                     "$d['seq'] = [int64]$s0['seq'] + 1; $n = [Collections.ObjectModel.ReadOnlyDictionary[string, object]]::new($d); "
                     "foreach ($o in @($p, $p.snap, $p.tick, $p.stop, $n)) { [Threading.Monitor]::Enter($o) }; [void]$p.exchange.Invoke($p.snap, $n); "
                     "[Threading.Thread]::Sleep(10000); [void]$p.increment.Invoke($p.tick)") + bounded(20, "6", 1) +
            "'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture)")
        m = re.search(r"STALLED=True ON=\[exe a\.exe\] SEC=([0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 4.0, f"a writer parked mid-publish held the waiter: {out}")

    def test_r7_p12_a3_a_stall_published_before_the_end_keeps_its_typed_refusal_when_the_waiter_first_looks_after_the_end(self) -> None:
        # A3, scaled (300 s -> 4 s, 60 s -> 1 s): the package zip absent (MISSING published), the exe's one read stamped at ~0.1 s, then 2.5 s with no progress: the
        # worker publishes the stall at ~2.6 s (its instant ~1.1 s), before the 4 s end; the waiter is away 5 s, past the end. The stall's instant came first, so the typed
        # refusal and the stalled file are kept. RED on e09d59a1 (red-a2-a3-e09d59a1.out.txt): UNREACHABLE (artifactsUnhashed), the plan's SHARE_UNREACHABLE.
        share = self.stage("p12-a3-stall-before-end", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestArtifactChunkDelayMs = 2500 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 4 -ArtifactStallSec 1\n"
            "'STATE=' + $r.state + ' UNHASHED=' + [bool]$r.artifactsUnhashed + ' STALL=[' + $r.artifactStall + '] PROBLEM=' + $r.artifactProblem")
        self.assertIn("STATE=STAGED UNHASHED=False STALL=[exe " + NAMES["exe"] + "] PROBLEM=BUILD_ARTIFACT_MISSING ", out, out)
        self.assertIn("packageZip " + NAMES["packageZip"], out, out)

    def test_r7_p12_a4_a_stall_the_waiter_observed_stops_the_worker_before_its_next_read(self) -> None:
        # A4, scaled (60 s -> 1 s): the healthy zip's first read is stamped; the worker is descheduled 3 s late in its second pre-read check, and the waiter observes the
        # 1 s gap, publishes stop and is itself descheduled 4 s before BeginStop (the finding's input: no pipeline stop reaches the worker in time). The resumed worker
        # issues no second read. RED on 297f5340's order (park between the clock sample and the stop read, the stop read removed; a mutation, r7 log): the second read was
        # issued after the observed deadline. Since fix iteration 1 the clock is the check's last read, so the worker also measures that pause itself.
        share = self.stage("p12-a4-stop", zip_mib=1)
        out = self.run_ps(
            "$log = [Collections.ArrayList]::Synchronized([Collections.ArrayList]::new())\n"
            "& (Get-Module VenueChain) { param($l) $script:VenueTestArtifactOpenLog = $l; $script:VenueTestPubParkFile = 'packageZip'; $script:VenueTestPubParkLateMs = 3000; $script:VenueTestPubParkNth = 4; $script:VenueTestPreStopDelayMs = 4000 } $log\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1\n"
            "[Threading.Thread]::Sleep(4000)\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] OPENED=[' + ($log -join ',') + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "] OPENED=[packageZip,packageZip:read]", out, out)

    # ---- r7 fix iteration 1 (pass 13, adversary-d846c9b6.json A1/A2) ----

    def test_r7_p13_a1_an_earlier_stall_wins_over_a_later_end_whatever_moment_the_waiter_samples_its_remainders(self) -> None:
        # A1, its input scaled: the zip absent (MISSING published), the exe stamped at ~0.1 s and then blocked 3 s (stall bound 1.25 s: the stall's instant ~1.35 s),
        # hash end 4 s. The waiter first looks at ~2 s: it samples its clock, then is descheduled 2.75 s before it samples its remainders (past the end). The stall came
        # before the end, so the typed refusal and the stalled exe are kept. RED (d846c9b6's comparison, stallAt - now against a remainder sampled 2.75 s later; a
        # mutation, r7 log): -0.65 against -0.75, the end won, UNREACHABLE (the plan's SHARE_UNREACHABLE).
        share = self.stage("p13-a1-end-instant", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 2000; $script:VenueTestWaiterJudgeDelayMs = 2750; $script:VenueTestArtifactChunkDelayMs = 3000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 4 -ArtifactStallSec 1.25\n"
            "'STATE=' + $r.state + ' UNHASHED=' + [bool]$r.artifactsUnhashed + ' STALL=[' + $r.artifactStall + '] PROBLEM=' + $r.artifactProblem")
        self.assertIn("STATE=STAGED UNHASHED=False STALL=[exe " + NAMES["exe"] + "] PROBLEM=BUILD_ARTIFACT_MISSING ", out, out)

    def test_r7_p13_a2_a_worker_paused_inside_a_check_while_the_waiter_is_away_opens_nothing_after_the_deadline(self) -> None:
        # A2, its input scaled: the waiter away 5 s (it publishes no stop), the worker parked 3 s late inside its exe pre-open check (stall bound 1 s, end 300 s). The
        # clock is the check's last read, so the resumed worker measures the 3 s gap itself and opens nothing. RED on d846c9b6 (red-p13-a2-d846c9b6.out.txt, the seam
        # between its clock sample and its stop read): OPENED=[...,exe], the exe opened after its stall deadline.
        share = self.stage("p13-a2-late-park", zip_mib=1)
        out = self.run_ps(
            "$log = [Collections.ArrayList]::Synchronized([Collections.ArrayList]::new())\n"
            "& (Get-Module VenueChain) { param($l) $script:VenueTestArtifactOpenLog = $l; $script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestPubParkFile = 'exe'; $script:VenueTestPubParkLateMs = 3000; $script:VenueTestPubParkNth = 2 } $log\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1\n"
            "[Threading.Thread]::Sleep(2000)\n"
            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] OPENED=[' + ($log -join ',') + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[exe " + NAMES["exe"] + "] OPENED=[", out, out)
        self.assertNotIn(",exe", out, out)

    # ---- r7 fix iteration 2 (pass 14, adversary-436298ad.json A1/A2) ----

    def test_r7_p14_a1_a_stall_that_expired_while_the_waiter_was_paused_after_its_clock_sample_still_wins_over_the_end(self) -> None:
        # A1, its input verbatim (the finding's own seam values): the zip absent (MISSING published), the exe stamped at ~0.1 s and then blocked 6 s (stall bound 1.25 s:
        # the stall's instant ~1.35 s), hash end 4 s; the waiter first looks at 0.5 s, samples its clock (age 0.4 s) and is descheduled 4 s, past the end. The snapshot is
        # judged against a clock read taken AFTER the snapshot (and the snapshot read again, unchanged), so the expired stall is seen and, coming before the end, wins
        # with its typed refusal. RED on 436298ad (this row, r7 log): the 0.4 s age sampled before the pause found no stall and the end won (UNREACHABLE).
        share = self.stage("p14-a1-age-after-pause", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        out = self.run_ps(
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 500; $script:VenueTestWaiterJudgeDelayMs = 4000; $script:VenueTestArtifactChunkDelayMs = 6000 }\n"
            f"$r = Get-VenueStagedBuildManifest -AgentShare '{share}' -SourceCommit '{SHA}' -VerifyArtifacts -TimeoutSec 30 -ArtifactTimeoutSec 4 -ArtifactStallSec 1.25\n"
            "'STATE=' + $r.state + ' UNHASHED=' + [bool]$r.artifactsUnhashed + ' STALL=[' + $r.artifactStall + '] PROBLEM=' + $r.artifactProblem")
        self.assertIn("STATE=STAGED UNHASHED=False STALL=[exe " + NAMES["exe"] + "] PROBLEM=BUILD_ARTIFACT_MISSING ", out, out)

    def test_r7_p14_a2_progress_is_watched_only_against_ends_on_its_own_clock(self) -> None:
        # A2: an end on another clock (a foreign -Clock, -EndUtc) can only be projected onto the progress clock by two reads, and that projection was off by the gap
        # between them (a 299.985 s stall lost to a 299.970 s projected end). With -Progress every end must be an instant on the progress clock itself, so a foreign
        # -Clock or an -EndUtc is refused as a usage error before any worker starts. RED on 436298ad (this row, r7 log): both were accepted and projected.
        out = self.run_ps(
            progress("exe a.exe", 1, 10) +
            "$other = [Diagnostics.Stopwatch]::StartNew()\n"
            "$a = try { & (Get-Module VenueChain) { param($c, $p) Invoke-VenueBoundedRead -ScriptText 'param($p) ''ok''' -Argument $p -TimeoutSec 5 -Clock $c -EndSec 5 -Progress $p -StallSec 1 } $other $p; 'ACCEPTED' } catch { 'REFUSED ' + $_.Exception.Message }\n"
            "$b = try { & (Get-Module VenueChain) { param($c, $p) Invoke-VenueBoundedRead -ScriptText 'param($p) ''ok''' -Argument $p -TimeoutSec 5 -Clock $c -EndSec 5 -EndUtc ([DateTime]::UtcNow.AddSeconds(5)) -Progress $p -StallSec 1 } $clock $p; 'ACCEPTED' } catch { 'REFUSED ' + $_.Exception.Message }\n"
            "'FOREIGN=' + $a\n'UTC=' + $b")
        self.assertIn("FOREIGN=REFUSED VENUE_BOUNDED_READ_USAGE", out, out)
        self.assertIn("UTC=REFUSED VENUE_BOUNDED_READ_USAGE", out, out)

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

    def test_r3_p6_a2_a_typed_artifact_refusal_names_the_stalled_file_too(self) -> None:
        # adversary-739331e3.json A2 sibling Invoke-VenueLeaseBatch.ps1:1783: the typed BUILD_ARTIFACT_* refusal carries stalled=<label>:<name> when the hash also stalled.
        # RED on 739331e3: that refusal named no stall.
        text = RUNNER.read_text(encoding="utf-8")
        self.assertRegex(text, r"Stop-PlanRefused \$ap\[0\] \$it\.item \"[^\n]*\$\(\$ap\[1\]\)\$\(if \(\$st\.artifactStall\) \{ ' stalled=' \+")


if __name__ == "__main__":
    unittest.main()
