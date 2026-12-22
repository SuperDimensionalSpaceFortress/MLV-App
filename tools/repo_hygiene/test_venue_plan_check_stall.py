"""VENUE-PLAN-CHECK-HASH-TIMEOUT-1: the lease batch plan check's artifact hash over a slow share.

Bachelor rounds r15/r16 refused three batches LEG_PLAN_REFUSED reason=SHARE_UNREACHABLE "the cached artifacts could not be hashed: no answer in 300 s": one cap over every
staged artifact, hashed with ComputeHash (4 KiB reads) over SMB, and a refusal that named no file. Get-VenueStagedBuildManifest -ArtifactStallSec now streams the hash in
1 MiB reads and ends it once a file stops moving for that long, naming the file (artifactStall); a slow file that keeps moving is never cut by it, and a wrong or missing
artifact is still refused by its typed code. The fake share is a local folder; the slow read is the module's test seam $script:VenueTestArtifactChunkDelayMs (a sleep after
each 1 MiB read), and a stall is that sleep made longer than the deadline.

r8 (hub ruling 2026-12-05T03:50Z, fallback (a)): the hash runs in a CHILD PROCESS (tools/profiling/dual-venue/VenueArtifactHashChild.ps1) that streams one timestamped
line per event; Invoke-VenueArtifactHashChild is the only judge and kills the child's whole tree at its deadline. The rows that drove the in-process waiter with a test
worker (r1-r7) drive it now with a test CHILD (a fake child script, $script:VenueTestArtifactHashChildPath), with the same schedule and the same assertion.
"""
from __future__ import annotations

import hashlib
import json
import os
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
CHILD = DV / "VenueArtifactHashChild.ps1"
PWSH = shutil.which("pwsh")
requires_windows_pwsh = unittest.skipIf(PWSH is None or sys.platform != "win32", "needs pwsh on Windows")

SHA = "e" * 40
S12 = SHA[:12]
NAMES = {"exe": f"MLVApp-playback-attr-3-cuda-{S12}.exe", "dll": f"igpu_recon_cuda-playback-attr-3-cuda-{S12}.dll",
         "packageZip": f"MLVApp-playback-attr-3-cuda-{S12}-pkg.zip"}
MANIFEST = f"playback-attr-3-cuda-{S12}-build.json"


def q(value: object) -> str:
    # a PowerShell single-quoted literal of a path or text (r7 pass-15 A8: an apostrophe in TEMP or the checkout is doubled, never a literal's end)
    return "'" + str(value).replace("'", "''") + "'"


# a fake child's head: its request (the waiter's), its stdout writer, and Say: one '<tick> <KIND> <payload>' line, with the tick now or the one given
FAKE_HEAD = (
    "$n = [int]$env:MLV_VENUE_HASH_REQ_PARTS\n"
    "$req = ConvertFrom-Json -InputObject (-join @(for ($k = 0; $k -lt $n; $k++) { [Environment]::GetEnvironmentVariable('MLV_VENUE_HASH_REQ_' + $k) }))\n"
    "$o = [IO.StreamWriter]::new([Console]::OpenStandardOutput(), [Text.UTF8Encoding]::new($false)); $o.NewLine = \"`n\"; $o.AutoFlush = $true\n"
    "function Say([string]$k, [string]$p = '', $t = $null) { if ($null -eq $t) { $t = [Diagnostics.Stopwatch]::GetTimestamp() }; "
    "$o.WriteLine([string]$t + ' ' + $k + $(if ($p) { ' ' + $p } else { '' })) }\n"
)
SEC = "[Globalization.CultureInfo]::InvariantCulture"


@requires_windows_pwsh
class PlanCheckStallTests(unittest.TestCase):
    def setUp(self) -> None:
        self.case = Path(tempfile.mkdtemp(prefix="venue-plan-stall-"))
        self.addCleanup(shutil.rmtree, self.case, True)
        self.fakes = 0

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
        ps = (f"Import-Module {q(MODULE)} -Force -DisableNameChecking\n"
              f"& (Get-Module VenueChain) {{ $script:VenueTestArtifactChunkDelayMs = {chunk_delay_ms} }}\n"
              "$sw = [Diagnostics.Stopwatch]::StartNew()\n"
              f"$r = Get-VenueStagedBuildManifest -AgentShare {q(share)} -SourceCommit '{SHA}' -VerifyArtifacts {args}\n"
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

    def run_ps(self, body: str) -> str:
        ps = f"Import-Module {q(MODULE)} -Force -DisableNameChecking\n{body}\nComplete-VenueProcess -ExitCode 0"
        p = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", ps], capture_output=True, text=True, timeout=180, stdin=subprocess.DEVNULL)
        return p.stdout + p.stderr

    def manifest(self, share: Path, args: str, seams: str = "", tail: str = "") -> str:
        # the real child through Get-VenueStagedBuildManifest, with module seams set first; $r is its result
        return self.run_ps(seams + f"$r = Get-VenueStagedBuildManifest -AgentShare {q(share)} -SourceCommit '{SHA}' -VerifyArtifacts {args}\n" + tail)

    def open_log(self) -> tuple[Path, str]:
        # r8: the child is another process, so its open/read log is a file (VenueTestArtifactOpenLogPath); OPENED joins its lines
        log = self.case / "open.log"
        return log, f"$script:VenueTestArtifactOpenLogPath = {q(log)}; "

    @staticmethod
    def opened(log: Path) -> str:
        return f"' OPENED=[' + $(if (Test-Path -LiteralPath {q(log)}) {{ (@(Get-Content -LiteralPath {q(log)}) -join ',') }} else {{ '' }}) + ']'"

    def fake(self, body: str) -> Path:
        self.fakes += 1
        path = self.case / f"fake-child-{self.fakes}.ps1"
        path.write_text(FAKE_HEAD + body + "\n", encoding="utf-8")
        return path

    def direct(self, child_body: str, stall: float, end: str, timeout: float = 20, item: str = "packageZip example-pkg.zip", seams: str = "", tail: str = "") -> str:
        # Invoke-VenueArtifactHashChild itself, with a fake child: $clock is the call clock, $end (a PowerShell expression on it) the hash's end, $r the result
        label, name = item.split(" ", 1)
        child = self.fake(child_body)
        return self.run_ps(
            "$clock = [Diagnostics.Stopwatch]::StartNew()\n"
            f"& (Get-Module VenueChain) {{ param($f) $script:VenueTestArtifactHashChildPath = $f; {seams} }} {q(child)}\n"
            f"$items = @(@{{ label = {q(label)}; name = {q(name)}; path = 'unused'; sha = 'unused' }})\n"
            f"$end = {end}\n"
            f"$r = & (Get-Module VenueChain) {{ param($c, $i, $e) Invoke-VenueArtifactHashChild -Items $i -Clock $c -EndSec $e -StallSec {stall} -TimeoutSec {timeout} }} $clock $items $end\n"
            + tail)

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

    def test_r1_a1_an_expired_stall_deadline_is_final_even_when_the_worker_answered_by_the_last_look(self) -> None:
        # adversary-d63c4843.json A1, its input: the waiter is descheduled 2 s (past the 1 s deadline) and the child, which never stamps after READY, answers at 1.5 s.
        # RED on d63c4843: answered=True (the stall was seen, then the answer acted on). r8: the END line's tick closes a 1.5 s interval, so it never counts.
        out = self.direct("Say READY; [Threading.Thread]::Sleep(1500); Say END 0", 1, "10", 10, seams="$script:VenueTestPreWaitDelayMs = 2000",
                          tail="'ANSWERED=' + $r.answered + ' ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=False ON=[packageZip example-pkg.zip]", out, out)

    def test_r1_a1_a_stall_the_worker_moved_past_while_the_waiter_was_away_is_still_seen(self) -> None:
        # the sibling the finding names: the real child reads 1 MiB of package zip, then 1.5 s of nothing (deadline 1 s); the waiter was descheduled 5 s across all of it.
        # RED on d63c4843: STAGED. Every line carries its own tick, so the expired interval is judged however late the waiter reads it.
        share = self.stage("sticky", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1",
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestArtifactChunkDelayMs = 1500 }\n",
                            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    def test_r2_a1_a_worker_that_finished_is_judged_on_its_result_not_on_the_age_of_its_last_stamp(self) -> None:
        # adversary-4b4bf595.json A1, on the waiter: the child stamps once and says finished at once; the waiter is descheduled after the launch until 2.5 s, past the
        # 1 s stall interval. No interval expired between the child's lines, so the answer is acted on. RED on 4b4bf595: ANSWERED=False (the finished stamp was aged).
        out = self.direct("Say READY; Say FILE 'manifest x-build.json'; Say LINE ok; Say END 1", 1, "10", 10, seams="$script:VenueTestPreWaitDelayMs = 2500",
                          tail="'ANSWERED=' + $r.answered + ' VALUE=[' + ($r.value -join ',') + '] ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=True VALUE=[ok] ON=[]", out, out)

    def test_r2_a1_the_finding_input_a_healthy_hash_the_waiter_first_sees_after_the_stall_interval_is_staged(self) -> None:
        # adversary-4b4bf595.json A1 input through the real child: the healthy fixture, -TimeoutSec 30 -ArtifactTimeoutSec 300; the hash of 1 MiB + a few KiB ends well under
        # a second, and the waiter is descheduled after the launch past the stall interval (scaled: -ArtifactStallSec 4, 7 s away, for the finding's 60 s and 61 s).
        # RED on 4b4bf595: UNREACHABLE with artifactStall naming the manifest (a valid plan refused SHARE_UNREACHABLE at Invoke-VenueLeaseBatch.ps1:1778).
        share = self.stage("healthy", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 4", "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 7000 }\n",
                            "'STATE=' + $r.state + ' PROBLEM=[' + $r.artifactProblem + '] STALL=[' + $r.artifactStall + '] SHA=' + $r.sha256")
        self.assertIn("STATE=STAGED PROBLEM=[] STALL=[] SHA=" + hashlib.sha256((share / "cache" / MANIFEST).read_bytes()).hexdigest(), out, out)

    def test_r2_a1_a_worker_that_had_a_real_gap_and_then_finished_is_still_stalled(self) -> None:
        # the control for the fix: a real 1.5 s gap (deadline 1 s) before the child's last lines; the waiter, away 2.5 s, still refuses it naming that file.
        out = self.direct("Say READY; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(1500); Say LINE ok; Say END 1", 1, "10", 10,
                          seams="$script:VenueTestPreWaitDelayMs = 2500", tail="'ANSWERED=' + $r.answered + ' ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=False ON=[exe a.exe]", out, out)

    # ---- r2 pass 3 (adversary-a9bd88ea.json), each RED on a9bd88ea ----

    def test_r2_p3_a1_a2_once_a_stall_is_latched_the_worker_opens_no_further_file(self) -> None:
        # A1/A2: the waiter judges the stall (1 s, live) while the child sleeps 1.5 s after the zip's first 1 MiB read, and kills it: no exe, dll or manifest is opened
        # after it, and no second read of the zip is issued (r2 iteration 2, adversary-a4712ed4.json A1). RED on a9bd88ea: the worker carried on.
        share = self.stage("latched", zip_mib=3)
        log, seam = self.open_log()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1",
                            "& (Get-Module VenueChain) { " + seam + "$script:VenueTestArtifactChunkDelayMs = 1500 }\n",
                            "[Threading.Thread]::Sleep(6000)\n'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']' + " + self.opened(log))
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "] OPENED=[packageZip,packageZip:read]", out, out)

    def test_r2_p3_a2_a_caller_descheduled_before_the_launch_does_not_spend_the_progress_deadline(self) -> None:
        # A2 first schedule: the caller pauses 3 s (past the 2 s deadline) before the launch. The progress interval starts at the child's READY, so the healthy hash is
        # STAGED. RED on a9bd88ea: the worker's first stamp recorded the caller's pause as a stall on packageZip and still did the I/O.
        share = self.stage("prebegin", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 2", "& (Get-Module VenueChain) { $script:VenueTestPreBeginDelayMs = 3000 }\n",
                            "'STATE=' + $r.state + ' PROBLEM=[' + $r.artifactProblem + '] STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=STAGED PROBLEM=[] STALL=[]", out, out)

    def test_r2_p3_a3_a_prompt_sharing_violation_keeps_its_cause_when_the_waiter_sees_it_late(self) -> None:
        # A3: the exe is held FileShare.None; the child's open throws at once (FAIL); the waiter first looks 3 s later (deadline 1 s). The error is the sharing violation, no
        # stall is named. RED on a9bd88ea: the throw skipped finished, the aged exe stamp was read as a stall.
        share = self.stage("sharing", zip_mib=1)
        exe = share / "cache" / NAMES["exe"]
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1",
                            f"$h = [IO.File]::Open({q(exe)}, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None)\n"
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 3000 }\n",
                            "$h.Dispose()\n'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] ERR=' + $r.error")
        self.assertIn("STATE=UNREACHABLE STALL=[] ERR=the cached artifacts could not be hashed: ", out, out)
        self.assertIn("being used by another process", out, out)

    def test_r2_p3_a4_the_stall_names_the_bytes_read_of_that_file_when_it_stalled(self) -> None:
        # A4: zip 1 MiB + 17 bytes, 1.5 s after each read (deadline 1 s), the waiter away 6 s: the zip stalled after 1048576 bytes. RED on a9bd88ea: the error printed the
        # shared counter after later files reset and refilled it.
        share = self.stage("bytes", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1",
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 6000; $script:VenueTestArtifactChunkDelayMs = 1500 }\n",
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
        # A8 (minor), its input: a finished mark that is not one ('END false', not a count of typed lines), then a child that sleeps 1.5 s and answers; deadline 1 s.
        # RED on a9bd88ea: answered. r8: an END whose count is not the typed lines sent is no protocol line, so nothing is answered.
        out = self.direct("Say READY; Say FILE 'exe a.exe'; Say END false; [Threading.Thread]::Sleep(1500); Say LINE ok; Say END 1", 1, "10", 10,
                          tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=False ERR=the hash child wrote a line outside its protocol: ", out, out)
        self.assertIn(" END false'", out, out)

    # ---- r3 (adversary-a5eb5b23.json A3/A5), each RED on a5eb5b23 ----

    def test_r3_a3_a_held_progress_lock_never_holds_the_waiter_past_its_end(self) -> None:
        # A3: the waiter must return at its end (2 s) whatever the other side does. r8: no lock exists; the child says READY and then never writes again for 15 s, stall 30 s
        # (so only the end can end it). RED on a5eb5b23: the pre-launch blocking Enter never returned (the 180 s subprocess timeout).
        out = self.direct("Say READY; [Threading.Thread]::Sleep(15000)", 30, "$clock.Elapsed.TotalSeconds + 2.0", 10,
                          tail="$over = $clock.Elapsed.TotalSeconds - $end\n"
                               f"'ANSWERED=' + $r.answered + ' OVER=' + $over.ToString('0.000', {SEC})")
        m = re.search(r"ANSWERED=False OVER=(-?[0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 0.2, f"the waiter ran past its end: {out}")

    def test_r3_a5_an_end_that_passed_first_is_the_refusal_never_a_later_stall_the_waiter_sees(self) -> None:
        # A5, the waiter: hash end 2 s, stall bound 3 s (so the end always expires first), one 1 MiB zip read and then 6 s with no progress; the waiter is away 5 s, past
        # both. The end is judged first and no stall after it: a plain no-answer refusal naming no file. RED on a5eb5b23: the later stall won (stalled=packageZip).
        share = self.stage("end-first-waiter", zip_mib=3)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 2 -ArtifactStallSec 3",
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestArtifactChunkDelayMs = 6000 }\n",
                            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] ERR=' + $r.error")
        self.assertIn("STATE=UNREACHABLE STALL=[] ERR=the cached artifacts could not be hashed: no answer in ", out, out)

    def test_r3_a5_the_worker_latches_no_stall_once_the_end_has_passed(self) -> None:
        # A5, the child: the same schedule, but the child resumes (4 s after its read, past the 2 s end) before the waiter (away 8 s) looks; it sees the end passed and stops
        # (HALT). The interval's instant came after the end, so no stall; a line after the end is never acted on. RED on a5eb5b23: stalled=packageZip.
        share = self.stage("end-first-worker", zip_mib=3)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 2 -ArtifactStallSec 3",
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 8000; $script:VenueTestArtifactChunkDelayMs = 4000 }\n",
                            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] ERR=' + $r.error")
        self.assertIn("STATE=UNREACHABLE STALL=[] ERR=the cached artifacts could not be hashed: ", out, out)
        self.assertIn("is never acted on", out, out)

    def test_r3_a5_control_a_stall_that_expired_before_the_end_is_still_the_stall(self) -> None:
        # the control: stall bound 1 s, hash end 30 s, 6 s with no progress after the first read and the waiter away 3 s. The stall expired first and is named.
        share = self.stage("stall-first", zip_mib=3)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 30 -ArtifactStallSec 1",
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 3000; $script:VenueTestArtifactChunkDelayMs = 6000 }\n",
                            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    # ---- r3 pass 6 (adversary-739331e3.json A1/A2), each RED on 739331e3 ----

    def test_r3_p6_a1_a_worker_paused_after_its_launch_past_the_stall_bound_is_a_stall(self) -> None:
        # A1: the healthy fixture, the child paused 3 s after READY (-TestArtifactDelayMs 3000) and the waiter away 5 s, stall bound 1 s. The child's first line after
        # READY closes a 3 s interval (a pause is a stall). RED on 739331e3: the first publication skipped the gap check and the plan was STAGED.
        share = self.stage("launch-gap", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1 -TestArtifactDelayMs 3000",
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 5000 }\n", "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    def test_r3_p6_a2_a_typed_refusal_kept_on_a_stall_still_names_the_file_that_stalled(self) -> None:
        # A2: the package zip absent (MISSING at once), then the exe's reads 1.5 s apart (stall bound 1 s). BUILD_ARTIFACT_MISSING is kept and artifactStall names the exe.
        # RED on 739331e3: the typed branch dropped the stall, so the plan omitted stalled=exe:<name>.
        share = self.stage("missing-then-stall-named", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        r, _, both = self.call(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1", chunk_delay_ms=1500)
        self.assertEqual(r["state"], "STAGED", both)
        self.assertTrue(r["artifactProblem"].startswith("BUILD_ARTIFACT_MISSING "), both)
        self.assertEqual(r["artifactStall"], "exe " + NAMES["exe"], both)

    # ---- r3 pass 7 (adversary-aad8eb66.json A1/A2), each RED on aad8eb66 ----

    def test_r3_p7_a1_a_stall_never_waits_on_the_workers_output(self) -> None:
        # A1: the stall must never wait on the producer's output. r8: the child writes HALF a line (no newline) and holds it 12 s; stall 1 s, end 10 s. The waiter's read of
        # that line is pending, never awaited past its deadline, so it refuses at about 1 s. RED on aad8eb66: the stall path's ReadAll waited for the holder (about 12 s).
        out = self.direct("Say READY; Say FILE 'exe a.exe'; $o.Write([string][Diagnostics.Stopwatch]::GetTimestamp() + ' REA'); [Threading.Thread]::Sleep(12000)", 1, "10", 10,
                          tail=f"'ANSWERED=' + $r.answered + ' ON=[' + $r.stalledOn + '] SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', {SEC})")
        m = re.search(r"ANSWERED=False ON=\[exe a\.exe\] SEC=([0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 4.0, f"the stall waited on the child's output: {out}")

    def test_r3_p7_a2_a_stall_latched_before_the_first_file_stamp_names_the_first_file(self) -> None:
        # A2: the healthy fixture, the child paused 3 s after READY, the waiter NOT paused (stall bound 1 s): the stall comes before the child's first FILE line, and the
        # interval starts on the first file, so it names it. RED on aad8eb66: STALL=[].
        share = self.stage("launch-gap-live", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 1 -TestArtifactDelayMs 3000", "",
                            "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    # ---- r3 pass 8 (adversary-bad58bdd.json A1/A2), each RED on bad58bdd ----

    def test_r3_p8_a1_typed_results_are_taken_with_the_latch_not_by_a_later_lock_try(self) -> None:
        # A1: the child sends a MISSING, then parks 10 s sending nothing; stall 1 s. The stall keeps the typed lines judged before it. RED on bad58bdd: PARTIAL=[].
        out = self.direct("Say READY; Say FILE 'exe a.exe'; Say LINE MISSING:packageZip:z.zip; [Threading.Thread]::Sleep(10000)", 1, "20", 20,
                          tail="'STALLED=' + [bool]$r.stalled + ' PARTIAL=[' + (@($r.partial) -join ',') + ']'")
        self.assertIn("STALLED=True PARTIAL=[MISSING:packageZip:z.zip]", out, out)

    def test_r3_p8_a2_a_worker_parked_holding_the_record_lock_is_still_judged_by_its_age(self) -> None:
        # A2: the child parks 10 s at once (no line after FILE); stall bound 1 s, end 6 s. The waiter refuses at the stall bound naming the file. RED on bad58bdd: the
        # wait ran to the end as a plain no-answer.
        out = self.direct("Say READY; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(10000)", 1, "6", 20,
                          tail=f"'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', {SEC})")
        m = re.search(r"STALLED=True ON=\[exe a\.exe\] SEC=([0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 4.0, out)

    # ---- r5 (adversary-3a21a870.json A1): a typed result sent before a stall, with the child parked ----

    def test_r5_a1_typed_results_survive_a_worker_parked_holding_the_record_lock(self) -> None:
        # A1 at the waiter: a MISSING is already sent, and the child parks 10 s; stall bound 1 s. The stall keeps it. RED on 3a21a870: PARTIAL=[].
        out = self.direct("Say READY; Say LINE MISSING:packageZip:z.zip; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(10000)", 1, "20", 20,
                          tail="'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] PARTIAL=[' + (@($r.partial) -join ',') + '] SEC=' + "
                               f"$clock.Elapsed.TotalSeconds.ToString('0.000', {SEC})")
        m = re.search(r"STALLED=True ON=\[exe a\.exe\] PARTIAL=\[MISSING:packageZip:z\.zip\] SEC=([0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 4.0, out)

    def park(self, share: Path, park_ms: int) -> dict:
        # the finding's schedule through the REAL child: it parks park_ms in its first parked check on the exe (the pre-lookup check); stall bound 1 s (the finding's 60 s
        # scaled), end 30 s / 300 s as the plan check passes them
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1",
                            f"& (Get-Module VenueChain) {{ $script:VenueTestPubParkFile = 'exe'; $script:VenueTestPubParkMs = {park_ms} }}\n",
                            "$o = [ordered]@{ state = [string]$r.state; artifactProblem = [string]$r.artifactProblem; artifactStall = [string]$r.artifactStall; unhashed = [bool]$r.artifactsUnhashed; error = [string]$r.error }\n"
                            "'RESULT=' + (ConvertTo-Json -Compress -InputObject $o)")
        m = re.search(r"^RESULT=(\{.*\})\s*$", out, re.M)
        self.assertIsNotNone(m, out)
        r = json.loads(m.group(1))
        r["out"] = out
        return r

    def test_r5_a1_a_missing_found_before_a_worker_parked_holding_the_lock_keeps_its_typed_refusal(self) -> None:
        # A1: the package zip absent (MISSING sent), the exe's FILE line sent, then the child parked 6 s in the exe's pre-lookup check. BUILD_ARTIFACT_MISSING names the zip
        # and the stall names the exe. RED on 3a21a870: UNREACHABLE (artifactsUnhashed, SHARE_UNREACHABLE).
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
        # A1: the stall names ONE line's file with that file's bytes: the zip's last read (1048593 bytes), then the child parks 10 s. Stall bound 1 s. RED on fa751c00:
        # "on exe a.exe after 1048593 bytes" (three separate field reads).
        out = self.direct("Say READY; Say FILE 'packageZip z.zip'; Say READ 1048593; [Threading.Thread]::Sleep(10000)", 1, "20", 20,
                          tail="'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] ERR=' + $r.error")
        self.assertIn("STALLED=True ON=[packageZip z.zip] ERR=no progress in 1 s on packageZip z.zip after 1048593 bytes of it", out, out)

    def test_r5_i1_a2_a_caller_descheduled_after_the_launch_never_erases_the_workers_gap(self) -> None:
        # A2, scaled (60 s -> 1 s): the caller is descheduled 3 s right after the launch, and the child's first line after READY comes 3.5 s later; it then hashes promptly.
        # The 3.5 s interval is a stall on the first file, whenever the waiter reads it. RED on fa751c00: STAGED.
        share = self.stage("a2-post-begin", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1 -TestArtifactDelayMs 3500",
                            "& (Get-Module VenueChain) { $script:VenueTestPostBeginDelayMs = 3000 }\n", "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    def test_r5_i2_a1_a_worker_that_publishes_first_while_the_caller_is_away_still_has_its_launch_gap_judged(self) -> None:
        # adversary-335614bc.json A1: the caller descheduled 3 s right after the launch, the child paused 1.5 s after READY (stall bound 1 s) and then hashing the healthy
        # fixture promptly, all before the caller resumes. The 1.5 s interval is a stall on the first file. RED on 335614bc: STAGED.
        share = self.stage("i2-first-pub-unjudged", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1 -TestArtifactDelayMs 1500",
                            "& (Get-Module VenueChain) { $script:VenueTestPostBeginDelayMs = 3000 }\n", "'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']'")
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "]", out, out)

    def test_r5_i1_a3_no_open_is_issued_once_the_progress_gap_has_expired(self) -> None:
        # A3: the child is parked 3 s (stall bound 1 s, hash end 300 s) in its second parked check on the exe, the pre-OPEN check: the waiter kills it at the deadline and
        # the exe is never opened. RED on fa751c00: the exe was opened after the expired gap.
        share = self.stage("a3-pre-open", zip_mib=1)
        log, seam = self.open_log()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1",
                            "& (Get-Module VenueChain) { " + seam + "$script:VenueTestPubParkFile = 'exe'; $script:VenueTestPubParkMs = 3000; $script:VenueTestPubParkNth = 2 }\n",
                            "[Threading.Thread]::Sleep(5000)\n'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']' + " + self.opened(log))
        self.assertIn("STATE=UNREACHABLE STALL=[exe " + NAMES["exe"] + "]", out, out)
        self.assertNotIn(",exe", out, out)

    # ---- r7 (pass 12, adversary-e09d59a1.json A1-A4), one row each ----

    def test_r7_p12_a1_a_waiter_paused_between_its_clock_sample_and_its_snapshot_read_never_ages_a_stale_snapshot(self) -> None:
        # A1, scaled (60 s -> 3 s): the child sends a line at 2 s and another at 4 s, then finishes; every interval is 2 s, under the 3 s bound. The waiter reads the counter
        # at about 0 s and is descheduled 3 s before its drain; that read is judged only when the drain finds nothing new, so it never ages the 2 s line.
        out = self.direct("Say READY; Say FILE 'packageZip z.zip'; [Threading.Thread]::Sleep(2000); Say READ 1048576; [Threading.Thread]::Sleep(2000); Say LINE ok; Say END 1",
                          3, "20", 20, seams="$script:VenueTestWaiterJudgeDelayMs = 3000",
                          tail="'ANSWERED=' + $r.answered + ' VALUE=[' + ($r.value -join ',') + '] ON=[' + $r.stalledOn + ']'")
        self.assertIn("ANSWERED=True VALUE=[ok] ON=[]", out, out)

    def test_r7_p12_a2_a_worker_parked_mid_publish_never_delays_the_waiter_past_either_deadline(self) -> None:
        # A2, scaled (60 s -> 1 s, 300 s -> 6 s): the child is parked 10 s in the MIDDLE of a line (written up to its kind, no newline), as a writer descheduled mid-publish.
        # The waiter only reads whole lines and refuses at the stall bound naming the file, long before the 6 s end. RED on e09d59a1: 10.1 s, past the 6 s end.
        out = self.direct("Say READY; Say FILE 'exe a.exe'; $o.Write([string][Diagnostics.Stopwatch]::GetTimestamp() + ' READ'); [Threading.Thread]::Sleep(10000)", 1, "6", 20,
                          tail=f"'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', {SEC})")
        m = re.search(r"STALLED=True ON=\[exe a\.exe\] SEC=([0-9.]+)", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 4.0, f"a child parked mid-line held the waiter: {out}")

    def test_r7_p12_a3_a_stall_published_before_the_end_keeps_its_typed_refusal_when_the_waiter_first_looks_after_the_end(self) -> None:
        # A3, scaled (300 s -> 4 s, 60 s -> 1 s): the package zip absent (MISSING), the exe's one read, then 2.5 s with no progress (the child HALTs); the waiter is away
        # 5 s, past the end. The stall's instant came first, so the typed refusal and the stalled file are kept. RED on e09d59a1: UNREACHABLE.
        share = self.stage("p12-a3-stall-before-end", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 4 -ArtifactStallSec 1",
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestArtifactChunkDelayMs = 2500 }\n",
                            "'STATE=' + $r.state + ' UNHASHED=' + [bool]$r.artifactsUnhashed + ' STALL=[' + $r.artifactStall + '] PROBLEM=' + $r.artifactProblem")
        self.assertIn("STATE=STAGED UNHASHED=False STALL=[exe " + NAMES["exe"] + "] PROBLEM=BUILD_ARTIFACT_MISSING ", out, out)
        self.assertIn("packageZip " + NAMES["packageZip"], out, out)

    def test_r7_p12_a4_a_stall_the_waiter_observed_stops_the_worker_before_its_next_read(self) -> None:
        # A4, scaled (60 s -> 1 s): the zip's first read is sent; the child is descheduled 3 s late in its second pre-read check, and the waiter observes the 1 s gap and
        # is itself descheduled 4 s before the kill. The resumed child measures its own gap and HALTs: no second read. RED on 297f5340's order: the second read was issued.
        share = self.stage("p12-a4-stop", zip_mib=1)
        log, seam = self.open_log()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1",
                            "& (Get-Module VenueChain) { " + seam + "$script:VenueTestPubParkFile = 'packageZip'; $script:VenueTestPubParkLateMs = 3000; "
                            "$script:VenueTestPubParkNth = 4; $script:VenueTestPreStopDelayMs = 4000 }\n",
                            "[Threading.Thread]::Sleep(4000)\n'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']' + " + self.opened(log))
        self.assertIn("STATE=UNREACHABLE STALL=[packageZip " + NAMES["packageZip"] + "] OPENED=[packageZip,packageZip:read]", out, out)

    # ---- r7 fix iteration 1 (pass 13, adversary-d846c9b6.json A1/A2) ----

    def test_r7_p13_a1_an_earlier_stall_wins_over_a_later_end_whatever_moment_the_waiter_samples_its_remainders(self) -> None:
        # A1, scaled: the zip absent (MISSING), the exe's read and then 3 s blocked (stall bound 1.25 s), hash end 4 s. The waiter first looks at about 2 s, reads the
        # counter, then is descheduled 2.75 s (past the end) before its drain. The stall came before the end, so the typed refusal and the stalled exe are kept.
        share = self.stage("p13-a1-end-instant", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 4 -ArtifactStallSec 1.25",
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 2000; $script:VenueTestWaiterJudgeDelayMs = 2750; $script:VenueTestArtifactChunkDelayMs = 3000 }\n",
                            "'STATE=' + $r.state + ' UNHASHED=' + [bool]$r.artifactsUnhashed + ' STALL=[' + $r.artifactStall + '] PROBLEM=' + $r.artifactProblem")
        self.assertIn("STATE=STAGED UNHASHED=False STALL=[exe " + NAMES["exe"] + "] PROBLEM=BUILD_ARTIFACT_MISSING ", out, out)

    def test_r7_p13_a2_a_worker_paused_inside_a_check_while_the_waiter_is_away_opens_nothing_after_the_deadline(self) -> None:
        # A2, scaled: the waiter away 5 s, the child parked 3 s late inside its exe pre-open check (stall bound 1 s, end 300 s). The check's counter read is its last, so the
        # resumed child measures the 3 s gap itself and opens nothing. RED on d846c9b6: OPENED=[...,exe].
        share = self.stage("p13-a2-late-park", zip_mib=1)
        log, seam = self.open_log()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 1",
                            "& (Get-Module VenueChain) { " + seam + "$script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestPubParkFile = 'exe'; $script:VenueTestPubParkLateMs = 3000; "
                            "$script:VenueTestPubParkNth = 2 }\n",
                            "[Threading.Thread]::Sleep(2000)\n'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + ']' + " + self.opened(log))
        self.assertIn("STATE=UNREACHABLE STALL=[exe " + NAMES["exe"] + "] OPENED=[", out, out)
        self.assertNotIn(",exe", out, out)

    # ---- r7 fix iteration 2 (pass 14, adversary-436298ad.json A1/A2) ----

    def test_r7_p14_a1_a_stall_that_expired_while_the_waiter_was_paused_after_its_clock_sample_still_wins_over_the_end(self) -> None:
        # A1: the zip absent (MISSING), the exe's read and then 6 s blocked (stall bound 1.25 s), hash end 4 s; the waiter first looks at 0.5 s, reads the counter and is
        # descheduled 4 s, past the end. The expired interval is judged against a later read, so the stall wins with its typed refusal. RED on 436298ad: UNREACHABLE.
        share = self.stage("p14-a1-age-after-pause", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 4 -ArtifactStallSec 1.25",
                            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 500; $script:VenueTestWaiterJudgeDelayMs = 4000; $script:VenueTestArtifactChunkDelayMs = 6000 }\n",
                            "'STATE=' + $r.state + ' UNHASHED=' + [bool]$r.artifactsUnhashed + ' STALL=[' + $r.artifactStall + '] PROBLEM=' + $r.artifactProblem")
        self.assertIn("STATE=STAGED UNHASHED=False STALL=[exe " + NAMES["exe"] + "] PROBLEM=BUILD_ARTIFACT_MISSING ", out, out)

    def test_r7_p14_a2_progress_is_watched_only_against_ends_on_its_own_clock(self) -> None:
        # A2: an end on another clock could only be projected by two reads. r8: the child's waiter takes ONE end (-EndSec on -Clock, turned into one counter instant before
        # the launch) and has no -EndUtc; a non-finite end is refused before anything starts; and the r7 snapshot protocol is gone (Invoke-VenueBoundedRead takes no -StallSec; a '-Progress' would bind as a prefix of the common -ProgressAction).
        out = self.run_ps(
            "$clock = [Diagnostics.Stopwatch]::StartNew(); $items = @(@{ label = 'exe'; name = 'a.exe'; path = 'x'; sha = 'y' })\n"
            "$a = try { & (Get-Module VenueChain) { param($c, $i) Invoke-VenueArtifactHashChild -Items $i -Clock $c -EndSec 5 -StallSec 1 -EndUtc ([DateTime]::UtcNow.AddSeconds(5)) } $clock $items; 'ACCEPTED' } catch { 'REFUSED ' + $_.FullyQualifiedErrorId }\n"
            "$b = try { & (Get-Module VenueChain) { param($c, $i) Invoke-VenueArtifactHashChild -Items $i -Clock $c -EndSec ([double]::NaN) -StallSec 1 } $clock $items; 'ACCEPTED' } catch { 'REFUSED ' + $_.Exception.Message }\n"
            "$c = try { & (Get-Module VenueChain) { param($c) Invoke-VenueBoundedRead -ScriptText 'param($p) 1' -Argument 1 -TimeoutSec 5 -Clock $c -EndSec 5 -StallSec 1 } $clock; 'ACCEPTED' } catch { 'REFUSED ' + $_.FullyQualifiedErrorId }\n"
            "'UTC=' + $a\n'NAN=' + $b\n'PROGRESS=' + $c")
        self.assertIn("UTC=REFUSED NamedParameterNotFound", out, out)
        self.assertIn("NAN=REFUSED VENUE_BOUNDED_READ_USAGE", out, out)
        self.assertIn("PROGRESS=REFUSED NamedParameterNotFound", out, out)

    # ---- r8 (hub ruling 2026-12-05T03:50Z, fallback (a)): the child process itself ----

    def alive(self, pid_expr: str) -> str:
        # PowerShell that waits up to 5 s for a pid to be gone and prints True when it is still alive
        return (f"$(& {{ param($p) $sw = [Diagnostics.Stopwatch]::StartNew(); while ($sw.Elapsed.TotalSeconds -lt 5) {{ if (-not (Get-Process -Id $p -ErrorAction SilentlyContinue)) "
                f"{{ return $false }}; [Threading.Thread]::Sleep(100) }}; $true }} ([int]{pid_expr}))")

    def test_r8_a_child_that_never_answers_is_killed_with_its_tree_at_the_start_bound(self) -> None:
        # a child that starts a grandchild and then never writes a line (not even READY): the start bound is -StallSec + VenueArtifactChildStartSec (1 s + 2 s here).
        # It is refused, typed, at that bound, and neither the child nor the grandchild is left running (asserted by pid).
        pid_file = self.case / "grandchild.pid"
        out = self.direct(
            "$g = [Diagnostics.Process]::Start([Diagnostics.ProcessStartInfo]@{ FileName = (Join-Path $PSHOME 'pwsh.exe'); Arguments = '-NoProfile -NonInteractive -Command Start-Sleep 60'; "
            f"UseShellExecute = $false; CreateNoWindow = $true }}); [IO.File]::WriteAllText({q(pid_file)}, [string]$g.Id); [Threading.Thread]::Sleep(60000)",
            1, "30", 30, seams="$script:VenueArtifactChildStartSec = 2.0",
            tail=f"$gp = [IO.File]::ReadAllText({q(pid_file)})\n"
                 f"'ANSWERED=' + $r.answered + ' SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', {SEC}) + ' CHILD_ALIVE=' + {self.alive('$r.childPid')} + "
                 f"' GRAND_ALIVE=' + {self.alive('$gp')} + ' ERR=' + $r.error")
        m = re.search(r"ANSWERED=False SEC=([0-9.]+) CHILD_ALIVE=False GRAND_ALIVE=False ERR=the hash child did not start in 3 s", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 8.0, out)

    def test_r8_a_child_that_goes_silent_after_ready_is_killed_at_the_stall_bound(self) -> None:
        # READY, the first file, then nothing for 60 s: refused at the 1 s stall bound naming that file, and the child's pid is gone
        out = self.direct("Say READY; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(60000)", 1, "30", 30,
                          tail=f"'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', {SEC}) + "
                               f"' CHILD_ALIVE=' + {self.alive('$r.childPid')}")
        m = re.search(r"STALLED=True ON=\[exe a\.exe\] SEC=([0-9.]+) CHILD_ALIVE=False", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 6.0, out)

    def test_r8_a_child_that_exits_non_zero_is_unreachable_with_its_exit_code_and_stderr(self) -> None:
        out = self.direct("Say READY; Say FILE 'exe a.exe'; [Console]::Error.WriteLine('boom from the child'); exit 3", 5, "30", 30,
                          tail="'ANSWERED=' + $r.answered + ' STALLED=' + [bool]$r.stalled + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=False STALLED=False ERR=the hash child ended without its END line (exit code 3; 0 typed lines; stderr: boom from the child)", out, out)

    def test_r8_a_child_that_writes_a_partial_result_is_never_answered(self) -> None:
        # a MISSING line and then the child ends with no END: the result is partial, so nothing typed is acted on (UNREACHABLE upstream), and no stall is named
        out = self.direct("Say READY; Say FILE 'packageZip z.zip'; Say LINE MISSING:packageZip:z.zip; exit 0", 5, "30", 30,
                          tail="'ANSWERED=' + $r.answered + ' STALLED=' + [bool]$r.stalled + ' VALUE=[' + (@($r.value) -join ',') + '] ERR=' + $r.error")
        self.assertIn("ANSWERED=False STALLED=False VALUE=[] ERR=the hash child ended without its END line (exit code 0; 1 typed lines", out, out)

    def test_r8_p15_a1_a_stall_line_read_in_a_later_drain_still_wins_with_its_typed_refusal(self) -> None:
        # pass-15 A1 (adversary-90a0abb0.json): an earlier stall must win over the end and keep its typed results, whatever drain first reads it. The zip absent (MISSING),
        # the exe's read then 6 s blocked (stall 1 s, end 4 s); the waiter reads the counter at once and is descheduled 5 s before its first drain, past the end. Every
        # line is judged in order, so the expired interval is found before the end. On 90a0abb0 the second snapshot look was not inspected (SHARE_UNREACHABLE).
        share = self.stage("p15-a1", zip_mib=1)
        (share / "cache" / NAMES["packageZip"]).unlink()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 4 -ArtifactStallSec 1",
                            "& (Get-Module VenueChain) { $script:VenueTestWaiterJudgeDelayMs = 5000; $script:VenueTestArtifactChunkDelayMs = 6000 }\n",
                            "'STATE=' + $r.state + ' UNHASHED=' + [bool]$r.artifactsUnhashed + ' STALL=[' + $r.artifactStall + '] PROBLEM=' + $r.artifactProblem")
        self.assertIn("STATE=STAGED UNHASHED=False STALL=[exe " + NAMES["exe"] + "] PROBLEM=BUILD_ARTIFACT_MISSING ", out, out)

    def forged(self, gap_extra: int) -> str:
        # a child that writes READY at its real tick t and then READ / LINE / END at t + stallTicks + gap_extra exactly: the production 60 s bound, 300 s end
        return self.direct("$t = [Diagnostics.Stopwatch]::GetTimestamp(); Say READY '' $t; Say FILE 'packageZip z.zip' $t; "
                           f"$u = $t + [long]$req.stallTicks + {gap_extra}; Say READ 4099 $u; Say LINE ok $u; Say END 1 $u; [Threading.Thread]::Sleep(500)", 60, "300", 300,
                           tail="'ANSWERED=' + $r.answered + ' STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + ']'")

    def test_r8_p15_a2_an_interval_of_exactly_the_bound_is_progress_and_one_tick_more_is_the_stall(self) -> None:
        # pass-15 A2 (60.00000000000001 from a float subtraction against an absolute test): r8 compares integer counter ticks with ONE form (O > L + stallTicks), so an
        # interval of exactly stallTicks is progress and one tick more is the stall, on both sides of the pipe
        out = self.forged(0)
        self.assertIn("ANSWERED=True STALLED=False ON=[]", out, out)
        out = self.forged(1)
        self.assertIn("ANSWERED=False STALLED=True ON=[packageZip z.zip]", out, out)

    def test_r8_p15_a3_an_answer_after_the_exact_end_is_never_acted_on_however_late_the_wait_started(self) -> None:
        # pass-15 A3: a wait sized before a pause may start past the end; no verdict depends on it. The child sleeps past the 2 s end and then answers (a real tick past the
        # end); the waiter is descheduled 3 s after sizing a wait and before starting it. The answer's own tick is past the end, so it is never acted on.
        out = self.direct("Say READY; Say FILE 'exe a.exe'; while ([Diagnostics.Stopwatch]::GetTimestamp() -le [long]$req.endTs) { [Threading.Thread]::Sleep(20) }; Say END 0",
                          30, "$clock.Elapsed.TotalSeconds + 2.0", 10, seams="$script:VenueTestPreSliceDelayMs = 3000",
                          tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=False ERR=no answer in ", out, out)
        self.assertIn("is never acted on", out, out)
        # and its boundary: an answer whose tick IS the end is in time (O > endTs is the only end test)
        out = self.direct("Say READY; Say END 0 ([long]$req.endTs)", 30, "$clock.Elapsed.TotalSeconds + 20.0", 30, tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=True ERR=", out, out)

    def test_r8_p15_a4_a_pause_late_in_the_pre_open_check_opens_nothing_with_less_than_the_floor_left(self) -> None:
        # pass-15 A4: -ArtifactMinSec 2, hash end 4 s, stall 10 s; the child parks 2.5 s late in the exe's pre-open check. The floor is read by that check's ONE counter read,
        # after the park, so it finds under 2 s left and sends NOTIME: the exe is never opened. On 90a0abb0 the floor was checked before the park (the exe opened).
        share = self.stage("p15-a4", zip_mib=1)
        log, seam = self.open_log()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 4 -ArtifactMinSec 2 -ArtifactStallSec 10",
                            "& (Get-Module VenueChain) { " + seam + "$script:VenueTestPubParkFile = 'exe'; $script:VenueTestPubParkLateMs = 2500; $script:VenueTestPubParkNth = 2 }\n",
                            "'STATE=' + $r.state + ' ERR=' + $r.error + ' |' + " + self.opened(log))
        self.assertIn("STATE=UNREACHABLE ERR=the cached artifacts could not be hashed: no time is left", out, out)
        self.assertNotIn(",exe", out, out)

    # ---- r8 fix iteration 1 (pass 16, adversary-3652b5a4.json A1-A9), RED on 3652b5a4 where noted ----

    GRANDCHILD = ("$g = [Diagnostics.Process]::Start([Diagnostics.ProcessStartInfo]@{ FileName = (Join-Path $PSHOME 'pwsh.exe'); "
                  "Arguments = '-NoProfile -NonInteractive -Command Start-Sleep 60'; UseShellExecute = $false; CreateNoWindow = $true }); ")

    def test_r8_p16_a1_a_root_that_exits_leaves_no_grandchild_behind(self) -> None:
        # A1, its input: the root starts a grandchild sleeping 60 s, sends READY and exits 3; stall 1 s, end 30 s. The tree kill runs whether or not the root has exited, and
        # is confirmed before the verdict returns: the grandchild's pid is gone. RED on 3652b5a4: the kill was skipped for an exited root (GRAND_ALIVE=True).
        pid_file = self.case / "grandchild-a1.pid"
        out = self.direct(self.GRANDCHILD + f"[IO.File]::WriteAllText({q(pid_file)}, [string]$g.Id); Say READY; exit 3", 1, "30", 30,
                          tail=f"$gp = [IO.File]::ReadAllText({q(pid_file)})\n"
                               f"'ANSWERED=' + $r.answered + ' KILLED=' + $r.killConfirmed + ' GRAND_ALIVE=' + {self.alive('$gp')} + ' ERR=' + $r.error")
        # (the grandchild inherited the child's stdout, so no EOF comes after the root's exit: the verdict is the stall at 1 s, and the tree kill still reaches it)
        self.assertIn("ANSWERED=False KILLED=True GRAND_ALIVE=False ERR=", out, out)

    def test_r8_p16_a1_with_the_job_proof_an_orphan_of_an_exited_middle_process_is_killed_too(self) -> None:
        # A1 with the job proof the runner loads (Initialize-VenueBoundedJobType): the root starts a MIDDLE pwsh that starts a grandchild and exits, then the root says
        # READY and goes silent. The grandchild's parent is dead, so no parent chain reaches it; it is in the root's job, and the job is terminated and read empty.
        pid_file = self.case / "grandchild-job.pid"
        middle = (f"$g = [Diagnostics.Process]::Start([Diagnostics.ProcessStartInfo]@{{ FileName = (Join-Path $PSHOME 'pwsh.exe'); Arguments = '-NoProfile -NonInteractive -Command Start-Sleep 60'; "
                  f"UseShellExecute = $false; CreateNoWindow = $true }}); [IO.File]::WriteAllText({q(pid_file)}, [string]$g.Id)")
        mid_file = self.case / "middle.ps1"
        mid_file.write_text(middle + "\n", encoding="utf-8")
        out = self.direct(f"$m = [Diagnostics.Process]::Start([Diagnostics.ProcessStartInfo]@{{ FileName = (Join-Path $PSHOME 'pwsh.exe'); Arguments = ('-NoProfile -NonInteractive -File \"' + {q(mid_file)} + '\"'); "
                          "UseShellExecute = $false; CreateNoWindow = $true }); [void]$m.WaitForExit(30000); Say READY; [Threading.Thread]::Sleep(60000)", 1, "60", 60,
                          seams="[void](Initialize-VenueBoundedJobType); $w = [Diagnostics.Stopwatch]::StartNew(); while (-not (Test-VenueBoundedJobReady) -and $w.Elapsed.TotalSeconds -lt 120) { [Threading.Thread]::Sleep(250) }; "
                                "$script:JobReadyForTest = [bool](Test-VenueBoundedJobReady)",
                          tail=f"$gp = [IO.File]::ReadAllText({q(pid_file)})\n"
                               "$jr = & (Get-Module VenueChain) { $script:JobReadyForTest }\n"
                               f"'JOB=' + $jr + ' STALLED=' + [bool]$r.stalled + ' KILLED=' + $r.killConfirmed + ' PROOF=' + $r.killProof + ' GRAND_ALIVE=' + {self.alive('$gp')}")
        self.assertIn("JOB=True STALLED=True KILLED=True PROOF=job GRAND_ALIVE=False", out, out)

    def test_r8_p16_a2_an_exhausted_end_launches_no_child(self) -> None:
        # A2, its input: -ArtifactTimeoutSec 2 -ArtifactStallSec 1 and a 3 s pause after the end is fixed and before the start. Nothing is launched (a fake child that would
        # leave a marker leaves none) and the refusal is typed. RED on 3652b5a4: the child started after the end.
        marker = self.case / "launched.marker"
        child = self.fake(f"[IO.File]::WriteAllText({q(marker)}, 'x'); Say READY; Say END 0")
        share = self.stage("p16-a2", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 2 -ArtifactStallSec 1",
                            f"& (Get-Module VenueChain) {{ param($f) $script:VenueTestArtifactHashChildPath = $f; $script:VenueTestPreBeginDelayMs = 3000 }} {q(child)}\n",
                            f"[Threading.Thread]::Sleep(1500)\n'STATE=' + $r.state + ' LAUNCHED=' + (Test-Path -LiteralPath {q(marker)}) + ' ERR=' + $r.error")
        self.assertIn("STATE=UNREACHABLE LAUNCHED=False ERR=the cached artifacts could not be hashed: no time is left before the hash's end to start it", out, out)

    def test_r8_p16_a3_a_pause_while_the_end_is_sampled_never_moves_the_end_earlier(self) -> None:
        # A3, scaled (100 s -> 3 s): the end is 6 s on the call clock; the waiter is paused 3 s inside its sample of it; the child answers at about 4.5 s. The end is the
        # clock's own start tick + 6 s (a bracket wider than 50 ms is read again), so the answer is in time. On 3652b5a4 the end was projected from the pre-pause read
        # (3 s early) and this answer read as late (by source trace; the seam is new in this iteration).
        out = self.direct("Say READY; [Threading.Thread]::Sleep(800); Say END 0", 30, "6.0", 10, seams="$script:VenueTestEndSampleDelayMs = 3000",
                          tail=f"'ANSWERED=' + $r.answered + ' SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', {SEC}) + ' ERR=' + $r.error")
        m = re.search(r"ANSWERED=True SEC=([0-9.]+) ERR=", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 6.0, out)

    def test_r8_p16_a4_the_first_read_of_a_file_needs_the_floor_left(self) -> None:
        # A4, its input: -ArtifactTimeoutSec 12 -ArtifactMinSec 8 -ArtifactStallSec 10, the child parked 5 s before the dll's FIRST read (parkNth 3). The first read is the hash's
        # start, so its check reads the floor: NOTIME, and the dll is never read. RED on 3652b5a4: the pre-read check skipped the floor and read the dll with 6 s left.
        share = self.stage("p16-a4", zip_mib=1)
        log, seam = self.open_log()
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 12 -ArtifactMinSec 8 -ArtifactStallSec 10",
                            "& (Get-Module VenueChain) { " + seam + "$script:VenueTestPubParkFile = 'dll'; $script:VenueTestPubParkMs = 5000; $script:VenueTestPubParkNth = 3 }\n",
                            "'STATE=' + $r.state + ' ERR=' + $r.error + ' |' + " + self.opened(log))
        self.assertIn("STATE=UNREACHABLE ERR=the cached artifacts could not be hashed: no time is left", out, out)
        self.assertNotIn("dll:read", out, out)

    def test_r8_p16_a5_the_in_process_hash_streams_1_mib_reads_and_still_hashes_exactly(self) -> None:
        # A5: the post-claim guard's in-process hash (no -ArtifactStallSec) reads in 1 MiB blocks as the preflight's child does; a sound 3 MiB build is STAGED and a wrong
        # digest is still its typed MISMATCH (the pin on the probe text is test_venue_lease_batch.py's TransformBlock order)
        r, _, both = self.call(self.stage("p16-a5", zip_mib=3), "-TimeoutSec 30 -ArtifactTimeoutSec 60")
        self.assertEqual((r["state"], r["artifactProblem"]), ("STAGED", ""), both)
        r, _, both = self.call(self.stage("p16-a5-bad", zip_mib=3, claim_override={"packageZip": "0" * 64}), "-TimeoutSec 30 -ArtifactTimeoutSec 60")
        self.assertTrue(r["artifactProblem"].startswith("BUILD_ARTIFACT_MISMATCH "), both)
        self.assertIn("packageZip " + NAMES["packageZip"] + " hashes to", r["artifactProblem"], both)

    def test_r8_p16_a6_a_request_of_any_path_length_reaches_the_child(self) -> None:
        # A6: the request never travels on the command line, so an item path of 40 000 characters (past the 32 767-character command line, and past one environment
        # variable: r9 splits it over two) reaches the child whole. RED on 3652b5a4: the base64 request was a command-line argument and Process.Start failed ("The filename
        # or extension is too long").
        child = self.fake("Say READY; Say LINE ('LEN:' + ([string]$req.items[0].path).Length); Say END 1")
        out = self.run_ps(
            "$clock = [Diagnostics.Stopwatch]::StartNew()\n"
            f"& (Get-Module VenueChain) {{ param($f) $script:VenueTestArtifactHashChildPath = $f }} {q(child)}\n"
            "$items = @(@{ label = 'packageZip'; name = 'z.zip'; path = ('C:\\' + ('x' * 39997)); sha = 'unused' })\n"
            "$r = & (Get-Module VenueChain) { param($c, $i) Invoke-VenueArtifactHashChild -Items $i -Clock $c -EndSec 30 -StallSec 10 } $clock $items\n"
            "'ANSWERED=' + $r.answered + ' VALUE=[' + ($r.value -join ',') + '] ERR=' + $r.error")
        self.assertIn("ANSWERED=True VALUE=[LEN:40000] ERR=", out, out)

    def test_r8_p16_a7_every_stall_bound_the_entry_point_accepts_is_taken(self) -> None:
        # A7, its input: -ArtifactStallSec 0.0005 (inside the public 0..600 range). It runs (a stall that small refuses the hash, typed), never a parameter error.
        # RED on 3652b5a4: the private [ValidateRange(0.001, 600.0)] threw.
        share = self.stage("p16-a7", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 300 -ArtifactStallSec 0.0005", "", "'STATE=' + $r.state + ' UNHASHED=' + [bool]$r.artifactsUnhashed")
        self.assertIn("STATE=UNREACHABLE UNHASHED=True", out, out)
        self.assertNotIn("Cannot validate", out, out)

    def test_r8_p16_a8_an_end_line_from_a_child_that_then_fails_is_never_an_answer(self) -> None:
        # A8, its input: READY, then the END line WITHOUT its line end, then exit 3 (EOF completes the line). An END answers only when the child then exits 0.
        # RED on 3652b5a4: answered=True. (r9, A7: that refusal is worded 'noexit', since the END line was read.)
        out = self.direct("Say READY; $o.Write([string][Diagnostics.Stopwatch]::GetTimestamp() + ' END 0'); $o.Flush(); exit 3", 5, "30", 30,
                          tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=False ERR=the hash child wrote its END line but did not then exit 0 before its end (exit code 3", out, out)

    def test_r8_p16_a9_the_child_refuses_a_request_with_no_item(self) -> None:
        # A9, its input: a request with items []: the child FAILs (exit 1), never READY then END 0. RED on 3652b5a4: END 0, exit 0. (r9: the request is in its environment)
        p = self.run_child({"items": [], "endTs": 1000000000000000000, "stallTicks": 600000000, "minTicks": 0})
        self.assertEqual(p.returncode, 1, p.stdout + p.stderr)
        self.assertRegex(p.stdout, r"(?m)^\d+ FAIL the request names no artifact to hash$")
        self.assertNotRegex(p.stdout, r"(?m)^\d+ END ")

    # ---- r8 fix iteration 2 (pass 17, adversary-d7dc2649.json A1-A3) ----

    def test_r8_p17_a1_an_exit_seen_after_the_end_is_never_an_answer(self) -> None:
        # A1, scaled: end 2 s, stall 5 s; the child sends END at once and exits 0, and the waiter is paused 2.5 s after sizing its wait for that exit (past the end). The exit
        # is seen past the end, so the END is never acted on. RED on d7dc2649 (by source trace; the seam is new in this iteration): answered=true.
        out = self.direct("Say READY; Say END 0", 5, "$clock.Elapsed.TotalSeconds + 2.0", 2, seams="$script:VenueTestPreExitWaitDelayMs = 2500",
                          tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=False ERR=no answer in ", out, out)
        self.assertIn("is never acted on", out, out)

    def test_r8_p17_a2_the_request_never_follows_tmp(self) -> None:
        # A2, its input: %TMP% / %TEMP% name another place (here a folder that does not exist: GetTempPath follows them, and the d7dc2649 write failed there; a share would
        # block it). The healthy hash is STAGED. (r9: the request is in the child's environment, so no folder is involved at all: test_r9_p18_a3_a4_...)
        share = self.stage("p17-a2", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 5",
                            f"$env:TMP = {q(self.case / 'no-such-tmp' / 'x')}; $env:TEMP = $env:TMP\n", "'STATE=' + $r.state + ' PROBLEM=[' + $r.artifactProblem + '] ERR=' + $r.error")
        self.assertIn("STATE=STAGED PROBLEM=[] ERR=", out, out)

    def test_r8_p17_a3_a_kill_names_how_far_its_proof_reaches(self) -> None:
        # A3 (minor): without the runner's job proof, killConfirmed covers the child's live parent chain only, and the result says so (killProof=tree); with it, 'job'
        # (test_r8_p16_a1_with_the_job_proof_... reads it)
        out = self.direct("Say READY; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(60000)", 1, "30", 30, seams="$script:VenueBoundedJobType = $false",
                          tail="'STALLED=' + [bool]$r.stalled + ' KILLED=' + $r.killConfirmed + ' PROOF=' + $r.killProof")
        self.assertIn("STALLED=True KILLED=True PROOF=tree", out, out)

    # ---- r9 (pass 18, adversary-d0956e70.json A1-A8 plus A10/A13), RED on d0956e70 where noted ----

    JOB_SEAMS = ("[void](Initialize-VenueBoundedJobType); $w = [Diagnostics.Stopwatch]::StartNew(); while (-not (Test-VenueBoundedJobReady) -and $w.Elapsed.TotalSeconds -lt 120) "
                 "{ [Threading.Thread]::Sleep(250) }; $script:JobReadyForTest = [bool](Test-VenueBoundedJobReady); ")

    @staticmethod
    def request_env(req: dict) -> dict[str, str]:
        # the child's request in its environment (r9): the compact JSON in parts of at most 30 000 characters, MLV_VENUE_HASH_REQ_0..n-1, n in MLV_VENUE_HASH_REQ_PARTS
        text = json.dumps(req, separators=(",", ":"))
        parts = [text[i:i + 30000] for i in range(0, len(text), 30000)] or [""]
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith("MLV_VENUE_HASH_REQ")}
        env["MLV_VENUE_HASH_REQ_PARTS"] = str(len(parts))
        for i, part in enumerate(parts):
            env[f"MLV_VENUE_HASH_REQ_{i}"] = part
        return env

    def run_child(self, req: dict | None = None, raw: str | None = None) -> subprocess.CompletedProcess:
        # the REAL child, started directly with a request (or a raw JSON text) in its environment
        env = self.request_env(req or {})
        if raw is not None:
            env["MLV_VENUE_HASH_REQ_PARTS"] = "1"
            env["MLV_VENUE_HASH_REQ_0"] = raw
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(CHILD)], capture_output=True, text=True, timeout=60,
                              stdin=subprocess.DEVNULL, env=env)

    def test_r9_p18_a1_a_child_that_ran_and_then_failed_its_stream_setup_is_confirmed_by_its_job(self) -> None:
        # A1, its input: the job path, CreateProcessW, assignment and resume succeed, then the first DvNewPipeStream throws (the runner's own fault seam). The child RAN, so
        # its kill is proved by its job (terminated and read empty), never 'none'. RED on d0956e70: the throw reached the catch with $proc unset (killProof=none).
        out = self.direct("Say READY; [Threading.Thread]::Sleep(60000)", 5, "30", 30,
                          seams=self.JOB_SEAMS + "& $script:VenueDvRunner { $script:DvNewPipeStream = { param([IntPtr]$h) throw [IO.IOException]::new('pipe setup failed') } }",
                          tail="$jr = & (Get-Module VenueChain) { $script:JobReadyForTest }\n"
                               "'JOB=' + $jr + ' ANSWERED=' + $r.answered + ' KILLED=' + $r.killConfirmed + ' PROOF=' + $r.killProof + ' ERR=' + $r.error")
        self.assertIn("JOB=True ANSWERED=False KILLED=True PROOF=job ERR=", out, out)
        self.assertIn("DV_GIT_STREAM_FAILED", out, out)

    def test_r9_p18_a2_a_native_start_failure_after_creation_stays_a_refusal_and_starts_nothing_else(self) -> None:
        # A2, its input: CreateProcessW succeeds and AssignProcessToJobObject returns false (the runner's fault + skip seams: the child is genuinely outside the job). The
        # typed failure is the refusal: no second Process.Start (a fake child that would leave a marker leaves none), and with no job to read the kill is not confirmed.
        # RED on d0956e70: the fallback started the child again and answered.
        marker = self.case / "launched-p18-a2.marker"
        out = self.direct(f"[IO.File]::WriteAllText({q(marker)}, 'x'); Say READY; Say END 0", 5, "30", 30,
                          seams=self.JOB_SEAMS + "& $script:VenueDvRunner { $script:DvNativeFault['AssignProcessToJobObject'] = $false; $script:DvNativeSkipCall['AssignProcessToJobObject'] = $true }",
                          tail=f"[Threading.Thread]::Sleep(1500)\n'ANSWERED=' + $r.answered + ' LAUNCHED=' + (Test-Path -LiteralPath {q(marker)}) + ' KILLED=' + $r.killConfirmed + "
                               "' PROOF=' + $r.killProof + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=False LAUNCHED=False KILLED=False PROOF=unproven ERR=", out, out)
        self.assertIn("DV_GIT_JOB_ASSIGN_FAILED", out, out)

    def test_r9_p18_a3_a4_the_request_travels_in_the_childs_environment_and_no_file_is_written(self) -> None:
        # A3/A4: the request file's folder could resolve to a share through a reparse point (A3) and its delete could fail unseen (A4). r9 writes no file: the request is
        # in the child's environment (process memory). A request root that is not local no longer matters (d0956e70 refused it: RED), and the waiter's body names no
        # file or folder call at all.
        out = self.direct("Say READY; Say LINE ('ITEMS:' + @($req.items).Count); Say END 1", 5, "30", 30, seams="$script:VenueTestRequestRoot = '\\\\localhost\\c$\\venue-hash'",
                          tail="'ANSWERED=' + $r.answered + ' VALUE=[' + ($r.value -join ',') + '] ERR=' + $r.error")
        self.assertIn("ANSWERED=True VALUE=[ITEMS:1] ERR=", out, out)
        text = MODULE.read_text(encoding="utf-8")
        start = text.index("function Invoke-VenueArtifactHashChild {")
        body = text[start:text.index("\nfunction ", start + 10)]
        for call in ("[IO.File]::", "[IO.Directory]::", "GetTempPath", "LocalApplicationData"):
            self.assertNotIn(call, body, call)
        self.assertNotIn("ReadAllText", CHILD.read_text(encoding="utf-8"))

    def test_r9_p18_a5_a_child_started_after_its_end_issues_no_artifact_io(self) -> None:
        # A5 (launch sibling): a child whose start was delayed past its end reads its request from memory and checks the end before its first lookup, so it HALTs with no
        # lookup, open or read. RED on d0956e70: the child had no environment request (it read a file first, before any deadline check).
        art = self.case / "a.exe"
        art.write_bytes(b"abc")
        log = self.case / "open-p18-a5.log"
        p = self.run_child({"items": [{"label": "exe", "name": "a.exe", "path": str(art), "sha": "0" * 64, "floor": True}], "endTs": 1, "stallTicks": 10**12, "minTicks": 0,
                            "startDelayMs": 0, "chunkDelayMs": 0, "openLogPath": str(log), "parkFile": "", "parkNth": 1, "parkMs": 0, "parkLateMs": 0})
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertRegex(p.stdout, r"\A\d+ READY\n\d+ HALT\n\Z")
        self.assertFalse(log.exists(), p.stdout)

    def test_r9_p18_a6_a_pause_inside_a_narrow_end_sample_never_moves_the_end(self) -> None:
        # A6: the end is the clock's own start + EndSec, exactly. The waiter is paused 45 ms (under d0956e70's 50 ms retry width) inside its sample of the clock; the child
        # reports the end it was handed and the test reads the clock's own start (its _startTimeStamp less _elapsed). RED on d0956e70: the end came about 45 ms early.
        out = self.direct("Say READY; Say LINE ('END_TS:' + [string]$req.endTs); Say END 1", 30, "20.0", 30, seams="$script:VenueTestEndSampleDelayMs = 45",
                          tail="$bf = [Reflection.BindingFlags]'NonPublic,Instance'\n"
                               "$st = [long][Diagnostics.Stopwatch].GetField('_startTimeStamp', $bf).GetValue($clock) - [long][Diagnostics.Stopwatch].GetField('_elapsed', $bf).GetValue($clock)\n"
                               "$want = $st + [long][Math]::Floor(20.0 * [double][Diagnostics.Stopwatch]::Frequency)\n"
                               "$got = [long](@($r.value | Where-Object { $_ -like 'END_TS:*' })[0] -replace '^END_TS:', '')\n"
                               "'ANSWERED=' + $r.answered + ' DIFF=' + ($got - $want)")
        self.assertIn("ANSWERED=True DIFF=0", out, out)

    def test_r9_p18_a7_a_sub_millisecond_remainder_still_observes_the_childs_exit(self) -> None:
        # A7, its input: END received, the child's zero exit already signalled, and 0.6 ms left when the exit wait is sized (the seam VenueTestExitLeftMs sets that remainder).
        # A positive remainder is waited for, rounded up, so the sound END answers. RED on d0956e70 plus that seam line: the >= 1 ms gate skipped the wait (partial).
        out = self.direct("Say READY; Say END 0; exit 0", 30, "30", 30, seams="$script:VenueTestPreWaitDelayMs = 1500; $script:VenueTestExitLeftMs = 0.6",
                          tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=True ERR=", out, out)

    def test_r9_p18_a8_a_stall_before_the_childs_eof_keeps_its_typed_refusal(self) -> None:
        # A8, its input: stall 1 s, end 30 s, the waiter away 5 s; the child sends MISSING and the exe's FILE line, then 2.5 s with nothing and exits 3. The EOF ends
        # the drain, but the interval after the exe's line expired first (before the end), so the stall wins with its typed line. RED on d0956e70: partial.
        out = self.direct("Say READY; Say LINE MISSING:packageZip:z.zip; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(2500); exit 3", 1, "30", 30,
                          seams="$script:VenueTestPreWaitDelayMs = 5000",
                          tail="'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] PARTIAL=[' + (@($r.partial) -join ',') + ']'")
        self.assertIn("STALLED=True ON=[exe a.exe] PARTIAL=[MISSING:packageZip:z.zip]", out, out)

    def test_r9_p18_a10_the_child_refuses_a_request_that_is_not_its_exact_shape(self) -> None:
        # A10 (minor): a root array, a string tick, a null or absent item list: each is a FAIL (exit 1), never READY then END. RED on d0956e70: no environment request.
        item = {"label": "exe", "name": "a.exe", "path": "C:\\fixture\\a.exe", "sha": "0" * 64, "floor": True}
        good = {"items": [item], "endTs": 10**18, "stallTicks": 600000000, "minTicks": 0}
        for name, raw in (("root-array", json.dumps([good])), ("string-tick", json.dumps({**good, "endTs": "1000000000000000000"})),
                          ("null-items", json.dumps({**good, "items": None})), ("no-items", json.dumps({k: v for k, v in good.items() if k != "items"})),
                          ("object-items", json.dumps({**good, "items": item}))):
            p = self.run_child(raw=raw)
            self.assertEqual(p.returncode, 1, name + ": " + p.stdout + p.stderr)
            self.assertRegex(p.stdout, r"(?m)^\d+ FAIL the request is not ", name)
            self.assertNotRegex(p.stdout, r"(?m)^\d+ END ", name)

    def test_r9_p18_a13_an_end_too_far_to_count_in_ticks_is_a_usage_refusal(self) -> None:
        # A13 (minor): -EndSec 1e20 is finite but its tick count is past Int64; it is refused as usage before anything starts. RED on d0956e70: an InvalidCast throw.
        out = self.run_ps(
            "$clock = [Diagnostics.Stopwatch]::StartNew(); $items = @(@{ label = 'exe'; name = 'a.exe'; path = 'x'; sha = 'y' })\n"
            "$a = try { & (Get-Module VenueChain) { param($c, $i) Invoke-VenueArtifactHashChild -Items $i -Clock $c -EndSec 1e20 -StallSec 1 } $clock $items; 'ACCEPTED' } catch { 'REFUSED ' + $_.Exception.Message }\n"
            "'HUGE=' + $a")
        self.assertIn("HUGE=REFUSED VENUE_BOUNDED_READ_USAGE", out, out)

    # ---- r9 fix iteration 1 (pass 19, adversary-6c7f510e.json A1-A6), RED on 6c7f510e (plus only the seam lines) ----

    def test_r9_p19_a1_no_child_is_created_after_the_end(self) -> None:
        # A1, its input: the warmed job path, end 2 s, stall 1 s, a 3 s pause after the end is fixed and before the start. The not-in-time check now precedes the CREATION
        # (the runner's start gate, which runs right after CreateProcessW, leaves a marker): nothing is created. RED on 6c7f510e: created suspended, only its resume refused.
        marker = self.case / "created-p19-a1.marker"
        out = self.direct("Say READY; Say END 0", 1, "2", 2,
                          seams=self.JOB_SEAMS + f"$script:VenueTestPreBeginDelayMs = 3000; & $script:VenueDvRunner {{ $script:DvStartGate = [scriptblock]::Create(\"[IO.File]::WriteAllText({q(marker)}, 'x')\") }}",
                          tail=f"$jr = & (Get-Module VenueChain) {{ $script:JobReadyForTest }}\n'JOB=' + $jr + ' ANSWERED=' + $r.answered + ' CREATED=' + (Test-Path -LiteralPath {q(marker)}) + "
                               "' PROOF=' + $r.killProof + ' ERR=' + $r.error")
        self.assertIn("JOB=True ANSWERED=False CREATED=False PROOF=none ERR=no time is left before the hash's end to start it", out, out)

    def test_r9_p19_a2_a_line_buffered_behind_a_pending_read_is_judged_before_any_expiry(self) -> None:
        # A2, scaled: start bound 3 s (stall 2 s + 1 s), the child sends READY, a READ and END at once and exits 0; the waiter is away 5 s and its first drain sees no line
        # (VenueTestDrainBlindOnce: the async read still pending across a poll). The child has exited, so its output is drained to its end before any expiry is judged:
        # the healthy hash answers. RED on 6c7f510e: the empty drain read the start bound as expired ('did not start').
        out = self.direct("Say READY; Say FILE 'packageZip z.zip'; Say READ 4099; Say READ 0; Say END 0; exit 0", 2, "30", 30,
                          seams="$script:VenueArtifactChildStartSec = 1.0; $script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestDrainBlindOnce = $true",
                          tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=True ERR=", out, out)

    def test_r9_p19_a3_a_line_delivered_after_its_interval_stops_the_child_before_its_next_read(self) -> None:
        # A3, scaled (60 s -> 1 s): the real child is parked 0.9 s before its first read (so that READ is stamped near the end of its interval), then 0.3 s between the
        # READ's stamp and its write, so the line is delivered past its interval while the stamp is not. The child measures that delivery against the interval the line
        # was due in, finds it expired, and issues no further read: one ':read' in the open log, and a HALT naming the late delivery. RED on 6c7f510e: the child adopted
        # the early stamp (its next check saw 0.3 s) and read on.
        art = self.case / "pkg.zip"
        art.write_bytes(bytes(i % 251 for i in range(3 * 1048576 + 5)))
        log = self.case / "open-p19-a3.log"
        p = self.run_child({"items": [{"label": "packageZip", "name": "pkg.zip", "path": str(art), "sha": "0" * 64, "floor": True}], "endTs": 10**18,
                            "stallTicks": 10000000, "minTicks": 0, "startDelayMs": 0, "chunkDelayMs": 0, "openLogPath": str(log), "parkFile": "packageZip",
                            "parkNth": 3, "parkMs": 900, "parkLateMs": 0, "sayParkKind": "READ", "sayParkMs": 300})
        reads = [l for l in log.read_text(encoding="utf-8").splitlines() if l.endswith(":read")] if log.exists() else []
        self.assertEqual(len(reads), 1, p.stdout)
        self.assertRegex(p.stdout, r"(?m)^\d+ HALT late \d+ \d+$")
        self.assertNotRegex(p.stdout, r"(?m)^\d+ END ")

    def test_r9_p19_a3_the_waiter_reads_a_late_delivery_halt_as_the_stall(self) -> None:
        # A3, the waiter's side: a child whose FILE line is stamped in time but whose own delivery check found it late sends 'HALT late <prev stamp> <delivered>'. The
        # waiter verifies it against the stamp it accepted and the same integers, so the child's stop and the waiter's verdict agree: the stall. (Fix iteration 2, pass-20
        # A2: the FILE line stamped after that interval's start was delivered after its end, so it is rolled back: the stall names the file in progress at the start, the
        # first item.)
        out = self.direct("$t = [Diagnostics.Stopwatch]::GetTimestamp(); Say READY '' $t; $u = $t + [long]$req.stallTicks - 5; Say FILE 'exe a.exe' $u; "
                          "$d = $t + [long]$req.stallTicks + 7; while ([Diagnostics.Stopwatch]::GetTimestamp() -le $d) { [Threading.Thread]::Sleep(5) }; Say HALT ('late ' + $t + ' ' + $d); "
                          "[Threading.Thread]::Sleep(500)", 1, "30", 30,
                          tail="'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] ERR=' + $r.error")
        self.assertIn("STALLED=True ON=[packageZip example-pkg.zip] ERR=", out, out)

    def test_r9_p19_a4_a_kill_that_returns_after_five_seconds_is_unconfirmed(self) -> None:
        # A4, its input (tree proof): the verdict, then Kill returns 5.3 s later (VenueTestKillDelayMs). The confirmation is bounded 5 s from the verdict, so a later
        # proof confirms nothing and the result is the unconfirmed refusal; the finally's repeat grants no second wait. RED on 6c7f510e: confirmed at 5.3 s.
        out = self.direct("Say READY; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(60000)", 1, "30", 30, seams="$script:VenueTestKillDelayMs = 5300",
                          tail=f"'KILLED=' + $r.killConfirmed + ' SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', {SEC}) + ' ERR=' + $r.error")
        m = re.search(r"KILLED=False SEC=([0-9.]+) ERR=the hash child's process tree could not be confirmed gone within 5 s", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 12.0, out)

    def test_r9_p19_a5_the_callers_refusal_carries_an_unconfirmed_kill(self) -> None:
        # A5, its input: a valid plan, the child created suspended and its job assignment refused. Get-VenueStagedBuildManifest's refusal (the text the lease batch prints)
        # and its result carry the kill's proof. RED on 6c7f510e: the 'unproven' result was dropped by the caller.
        share = self.stage("p19-a5", zip_mib=1)
        out = self.manifest(share, "-TimeoutSec 30 -ArtifactTimeoutSec 120 -ArtifactStallSec 5",
                            "& (Get-Module VenueChain) { " + self.JOB_SEAMS + "& $script:VenueDvRunner { $script:DvNativeFault['AssignProcessToJobObject'] = $false; "
                            "$script:DvNativeSkipCall['AssignProcessToJobObject'] = $true } }\n",
                            "'STATE=' + $r.state + ' KC=' + $r.artifactKillConfirmed + ' KP=' + $r.artifactKillProof + ' ERR=' + $r.error")
        self.assertIn("STATE=UNREACHABLE KC=False KP=unproven ERR=", out, out)
        self.assertIn("the hash child's kill is unconfirmed (killProof=unproven)", out, out)

    def test_r9_p19_a6_an_eof_seen_after_the_end_is_the_end(self) -> None:
        # A6, scaled: end 2 s, stall 30 s; the child's last line is in time, it exits 3 without END after the end, and the waiter first looks at 4 s. The end came first:
        # the refusal is the end's, never a partial result. RED on 6c7f510e: 'ended without its END line'.
        out = self.direct("Say READY; Say FILE 'exe a.exe'; while ([Diagnostics.Stopwatch]::GetTimestamp() -le [long]$req.endTs) { [Threading.Thread]::Sleep(20) }; exit 3",
                          30, "$clock.Elapsed.TotalSeconds + 2.0", 10, seams="$script:VenueTestPreWaitDelayMs = 4000",
                          tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=False ERR=no answer in ", out, out)

    # ---- r9 fix iteration 2 (pass 20, adversary-fe9f87bc.json A1/A2/A5/A6/A7), RED on fe9f87bc (plus only the seam lines) ----

    def p20_request(self, art: Path, **extra: object) -> dict:
        return {"items": [{"label": "packageZip", "name": "pkg.zip", "path": str(art), "sha": "0" * 64, "floor": True}], "endTs": 10**18, "stallTicks": 10000000,
                "minTicks": 0, "startDelayMs": 0, "chunkDelayMs": 0, "openLogPath": "", "parkFile": "", "parkNth": 1, "parkMs": 0, "parkLateMs": 0, **extra}

    def test_r9_p20_a1_a_late_end_or_a_late_ready_never_answers(self) -> None:
        # A1 (blocker), the child's side: (a) its END stamped in time but delivered 1.2 s later (stall 1 s) is followed by 'HALT late' and a non-zero exit, so the waiter's
        # exit check refuses it (an END answers only with a zero exit); (b) READY delivered past the start bound the waiter set (startTs + startTicks, in the request)
        # stops the child before any file. RED on fe9f87bc: the late END exited 0, and READY was never checked.
        art = self.case / "p20-a1.zip"
        art.write_bytes(b"abc")
        p = self.run_child(self.p20_request(art, sayParkKind="END", sayParkMs=1200))
        self.assertEqual(p.returncode, 1, p.stdout + p.stderr)
        self.assertRegex(p.stdout, r"(?m)^\d+ END 1\n\d+ HALT late \d+ \d+$")
        p = self.run_child(self.p20_request(art, startTs=1, startTicks=1))
        self.assertRegex(p.stdout, r"\A\d+ READY\n\d+ HALT late 1 \d+\n\Z")

    def test_r9_p20_a1_the_waiter_refuses_an_end_followed_by_a_late_halt(self) -> None:
        # A1, the waiter's side (a regression guard, not a RED row: the waiter already refused a non-zero exit after END): END stamped in time, then 'HALT late' and
        # exit 1 (the child's late-END stop) is never answered
        out = self.direct("$t = [Diagnostics.Stopwatch]::GetTimestamp(); Say READY '' $t; Say END 0 $t; Say HALT ('late ' + $t + ' ' + ($t + [long]$req.stallTicks + 1)); exit 1",
                          1, "30", 30, tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=False ERR=", out, out)

    def test_r9_p20_a2_a_late_halt_rolls_back_every_line_stamped_after_its_interval_start(self) -> None:
        # A2: FILE exe at s, then LINE MISSING stamped in time but (by the child's own reading) delivered past s + stall, then 'HALT late s d'. The stall is the interval
        # that began at s: the late MISSING is not a typed result and the file is the one in progress at s. And when the HALT's own tick is past the end, the stall's
        # instant s + stall still came first. RED on fe9f87bc: PARTIAL kept the late MISSING; the HALT past the end read 'late'.
        child = ("$t = [Diagnostics.Stopwatch]::GetTimestamp(); Say READY '' $t; Say FILE 'exe a.exe' $t; Say LINE MISSING:exe:a.exe ($t + [long]$req.stallTicks - 5); "
                 "$d = $t + [long]$req.stallTicks + 7; while ([Diagnostics.Stopwatch]::GetTimestamp() -le {wait}) {{ [Threading.Thread]::Sleep(5) }}; Say HALT ('late ' + $t + ' ' + $d); "
                 "[Threading.Thread]::Sleep(500)")
        tail = "'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] PARTIAL=[' + (@($r.partial) -join ',') + ']'"
        out = self.direct(child.format(wait="$d"), 1, "30", 30, tail=tail)
        self.assertIn("STALLED=True ON=[exe a.exe] PARTIAL=[]", out, out)
        # the priority variant, its input: the interval's instant s + stall is 0.05 s before the end, and the HALT (sent once the end passed) is read with the rest by a
        # waiter away until then. RED on fe9f87bc: the HALT's own tick past the end read 'late'.
        prio = ("$t = [long]$req.endTs - [long]$req.stallTicks - 500000; Say READY '' $t; Say FILE 'exe a.exe' $t; Say LINE MISSING:exe:a.exe ($t + [long]$req.stallTicks - 5); "
                "while ([Diagnostics.Stopwatch]::GetTimestamp() -le [long]$req.endTs) { [Threading.Thread]::Sleep(5) }; Say HALT ('late ' + $t + ' ' + ($t + [long]$req.stallTicks + 7)); "
                "[Threading.Thread]::Sleep(500)")
        out = self.direct(prio, 1, "$clock.Elapsed.TotalSeconds + 5.0", 30, seams="$script:VenueTestPreWaitDelayMs = 7000", tail=tail)
        self.assertIn("STALLED=True ON=[exe a.exe] PARTIAL=[]", out, out)

    def test_r9_p20_a5_the_five_seconds_run_from_the_verdict_on_every_path(self) -> None:
        # A5: (a) a native start failure whose own cleanup takes 5.3 s (the runner's DvCleanupGate) confirms nothing afterwards; (b) a 5.3 s pause after the verdict and
        # before the kill (VenueTestPreStopDelayMs) leaves no 5 s for the proof. RED on fe9f87bc: both read killConfirmed=True.
        out = self.direct("Say READY; [Threading.Thread]::Sleep(60000)", 5, "30", 30,
                          seams=self.JOB_SEAMS + "& $script:VenueDvRunner { $script:DvNewPipeStream = { param([IntPtr]$h) throw [IO.IOException]::new('pipe setup failed') }; "
                                "$script:DvCleanupGate = { [Threading.Thread]::Sleep(5300) } }",
                          tail="'ANSWERED=' + $r.answered + ' KILLED=' + $r.killConfirmed + ' PROOF=' + $r.killProof")
        self.assertIn("ANSWERED=False KILLED=False PROOF=job", out, out)
        out = self.direct("Say READY; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(60000)", 1, "30", 30, seams="$script:VenueTestPreStopDelayMs = 5300",
                          tail="'KILLED=' + $r.killConfirmed + ' ERR=' + $r.error")
        self.assertIn("KILLED=False ERR=the hash child's process tree could not be confirmed gone within 5 s", out, out)

    def test_r9_p20_a6_an_exited_childs_lines_are_waited_for_however_late_their_read_completes(self) -> None:
        # A6, scaled: start bound 3 s, end 30 s; a healthy child answers at once and exits; the waiter first drains at 5 s and every drain is blind until 7 s (a read
        # completion delayed past one 1 s settle). The exited child's output is waited for until it is read (bounded by the end): answered. RED on fe9f87bc: 'did not start'.
        out = self.direct("Say READY; Say FILE 'packageZip z.zip'; Say READ 4099; Say READ 0; Say END 0; exit 0", 2, "30", 30,
                          seams="$script:VenueArtifactChildStartSec = 1.0; $script:VenueTestPreWaitDelayMs = 5000; $script:VenueTestDrainBlindUntilMs = 7000",
                          tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=True ERR=", out, out)

    def test_r9_p20_a7_a_wait_sized_before_a_pause_grants_nothing_past_the_end(self) -> None:
        # A7, scaled: end 3 s, stall 30 s; END at once, the child alive 5 s more; the waiter pauses 3 s (past the end) between sizing its exit wait and dispatching it.
        # The wait is re-sized from a read after the pause: nothing is left, so it looks once, the END is refused and the child killed at once. RED on fe9f87bc: the
        # stale 2.4 s grant ran past the end (the result came at about 5.5 s).
        out = self.direct("Say READY; Say END 0; [Threading.Thread]::Sleep(5000); exit 0", 30, "$clock.Elapsed.TotalSeconds + 3.0", 10,
                          seams="$script:VenueTestPreExitWaitDelayMs = 3000",
                          tail=f"'ANSWERED=' + $r.answered + ' SEC=' + $clock.Elapsed.TotalSeconds.ToString('0.000', {SEC}) + ' ERR=' + $r.error")
        m = re.search(r"ANSWERED=False SEC=([0-9.]+) ERR=no answer in ", out)
        self.assertIsNotNone(m, out)
        self.assertLess(float(m.group(1)), 4.8, out)

    # ---- r12 (sol r11 B2/B3 on 135b8197, pass 22 A1-A6/A8/A10), RED on 135b8197 (plus only the r12 seam lines for the B3 rows) ----

    STALL_TAIL = "'STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] PARTIAL=[' + (@($r.partial) -join ',') + '] ERR=' + $r.error"

    def test_r12_b2_a_missing_before_an_end_delivered_late_keeps_its_typed_refusal(self) -> None:
        # sol B2 / pass 22 A1, its input: MISSING:zip:z.zip, END 1 stamped in time, then a valid 'HALT late s d' (the END itself was delivered past its interval) and exit 1.
        # The HALT decides the stall, with the MISSING accepted before it and the file in progress. RED on 135b8197: the waiter stopped at END, read 'noexit' and returned
        # the generic refusal with no typed line (SHARE_UNREACHABLE instead of BUILD_ARTIFACT_MISSING).
        child = ("$t = [Diagnostics.Stopwatch]::GetTimestamp(); Say READY '' $t; Say FILE 'packageZip z.zip' $t; Say LINE MISSING:packageZip:z.zip $t; Say END 1 ($t + 1); "
                 "$d = $t + [long]$req.stallTicks + 7; while ([Diagnostics.Stopwatch]::GetTimestamp() -le $d) { [Threading.Thread]::Sleep(5) }; Say HALT ('late ' + $t + ' ' + $d); exit 1")
        out = self.direct(child, 1, "30", 30, tail=self.STALL_TAIL)
        self.assertIn("STALLED=True ON=[packageZip z.zip] PARTIAL=[MISSING:packageZip:z.zip]", out, out)

    def test_r12_b2_a_fail_delivered_late_is_the_stall_with_its_typed_lines(self) -> None:
        # sol B2, the FAIL sibling: a typed MISMATCH, then FAIL stamped in time, then the child's 'HALT late' naming the FAIL's late delivery, exit 1. RED on 135b8197: 'fail'
        # returned the FAIL's message and dropped the MISMATCH.
        # r16 (sol r15 B1): the FAIL is WRITTEN at its late delivery d (t + stall + 0.2 s; times from the launch, t = 2 s), the waiter is away until 3.6 s and reads it
        # then, and the child is descheduled 1 s before its HALT, so termination (requested at the FAIL's decision, r15) comes before the HALT exists, with NO pre-stop
        # delay. The FAIL was read after the waiter saw its interval expire and nothing confirmed it: the stall, with the MISMATCH. (r12-r14 wrote the FAIL at once, so a
        # prompt waiter read it inside its interval, which no late delivery can be; r15 then held the kill 1.5 s for the HALT.) RED on 41fe1165: 'fail', no typed line.
        child = (self.AT + self.BURST + '$t = At 2.0; Till $t; Burst @("$t READY", "$t FILE exe a.exe", "$t LINE MISMATCH:exe:a.exe:00"); '
                 "$d = $t + [long]$req.stallTicks + [long](0.2 * $f); Till $d; Say FAIL 'sharing violation' ($t + 1); Till ($d + [long]$f); Say HALT ('late ' + $t + ' ' + $d); exit 1")
        out = self.direct(child, 1, "30", 30, seams="$script:VenueTestPreWaitDelayMs = 3600", tail=self.STALL_TAIL)
        self.assertIn("STALLED=True ON=[exe a.exe] PARTIAL=[MISMATCH:exe:a.exe:00]", out, out)
        # the real child's side: a FAIL whose own delivery is late (parked 1.2 s past a 1 s interval) is followed by the HALT naming it. RED on 135b8197: FAIL alone.
        art = self.case / "r12-b2-fail.zip"
        art.write_bytes(b"abc")
        with open(art, "r+b"):
            p = self.run_child(self.p20_request(art, sayParkKind="FAIL", sayParkMs=1200))
        self.assertEqual(p.returncode, 1, p.stdout + p.stderr)
        self.assertRegex(p.stdout, r"(?m)^\d+ FAIL [^\n]*\n\d+ HALT late \d+ \d+\n?\Z")

    def test_r12_b2_a_valid_halt_whose_interval_reaches_the_end_is_the_end(self) -> None:
        # sol B2 / pass 22 A2, scaled: last accepted tick s, stall 2 s, end 1.5 s after the call starts, the late delivery d at s + 2 s, read by a waiter away until 3.5 s. The
        # end came before the interval's instant s + stall: the end is the refusal. RED on 135b8197: the well-formed HALT read 'outside its protocol'.
        child = ("$t = [Diagnostics.Stopwatch]::GetTimestamp(); Say READY '' $t; Say FILE 'exe a.exe' $t; $d = $t + [long]$req.stallTicks + 7; "
                 "while ([Diagnostics.Stopwatch]::GetTimestamp() -le $d) { [Threading.Thread]::Sleep(5) }; Say HALT ('late ' + $t + ' ' + $d); [Threading.Thread]::Sleep(3000)")
        out = self.direct(child, 2, "$clock.Elapsed.TotalSeconds + 1.5", 30, seams="$script:VenueTestPreWaitDelayMs = 3500", tail=self.STALL_TAIL)
        self.assertIn("STALLED=False ON=[] PARTIAL=[] ERR=no answer in ", out, out)

    def test_r12_b2_an_eof_found_by_a_drain_after_a_stale_sample_is_judged_by_the_earlier_expiry(self) -> None:
        # sol B2 / pass 22 A4, scaled (sample 0.1 s, stall 1.7 s, end 8 s, EOF seen at 9 s): the child sends READY, FILE, a MISSING and exits 3 without END; stall 1.5 s,
        # end 3 s. The drain that reads them takes 4.5 s after the MISSING (VenueTestPostLineDelayMs), so it finds the EOF too, with its sample taken before it. The interval
        # (FILE + 1.5 s) expired before the end: the stall, with the MISSING. RED on 135b8197: the stale sample missed the stall and the EOF read as the end.
        child = "Say READY; Say FILE 'exe a.exe'; Say LINE MISSING:exe:a.exe; exit 3"
        out = self.direct(child, 1.5, "$clock.Elapsed.TotalSeconds + 3.0", 30, seams="$script:VenueTestPostLineDelayMs = 4500", tail=self.STALL_TAIL)
        self.assertIn("STALLED=True ON=[exe a.exe] PARTIAL=[MISSING:exe:a.exe]", out, out)

    def test_r12_b3_a_native_start_that_takes_long_before_its_stream_setup_fails_still_gets_its_5_s_of_proof(self) -> None:
        # sol B3 / INV-4: the native start takes 5.3 s (DvStartGate) before its stream setup fails. Its one 5 s cleanup allowance starts when the failure is DECIDED, so the
        # job reads empty inside it: confirmed. RED on 135b8197: the clock started before the start, so the proof was read past 5 s (killConfirmed=False). The r9 A5 row (a
        # 5.3 s CLEANUP, inside the allowance) stays unconfirmed (test_r9_p20_a5).
        out = self.direct("Say READY; [Threading.Thread]::Sleep(60000)", 5, "30", 30,
                          seams=self.JOB_SEAMS + "& $script:VenueDvRunner { $script:DvStartGate = { [Threading.Thread]::Sleep(5300) }; "
                                "$script:DvNewPipeStream = { param([IntPtr]$h) throw [IO.IOException]::new('pipe setup failed') } }",
                          tail="'ANSWERED=' + $r.answered + ' KILLED=' + $r.killConfirmed + ' PROOF=' + $r.killProof")
        self.assertIn("ANSWERED=False KILLED=True PROOF=job", out, out)

    def test_r12_hardening_a_request_missing_a_part_is_a_fail(self) -> None:
        # sol hardening / pass 22 A8: MLV_VENUE_HASH_REQ_PARTS=2, the whole JSON in part 0, part 1 unset. RED on 135b8197: the child hashed the file and wrote END 0.
        art = self.case / "r12-a8.zip"
        art.write_bytes(b"abc")
        env = self.request_env(self.p20_request(art))
        env["MLV_VENUE_HASH_REQ_PARTS"] = "2"
        p = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(CHILD)], capture_output=True, text=True, timeout=60, stdin=subprocess.DEVNULL, env=env)
        self.assertEqual(p.returncode, 1, p.stdout + p.stderr)
        self.assertRegex(p.stdout, r"\A\d+ FAIL the request is not whole: part 1 of 2 is missing\n\Z")

    def test_r12_b3_timing_sweep_no_wait_grants_time_its_target_had_already_spent(self) -> None:
        # TIMING_SWEEP (sol B3, pass 22 A3/A10): one waiter, three phases, each with a pause P swept across the end (end 3 s; P = 0 .. 3.6 s in 0.6 s steps):
        # - launch: P before the launch (VenueTestPreBeginDelayMs): once less than the floor is left, no child is started (childPid empty), otherwise one is;
        # - I/O: P between the drain's pace grant being sized and dispatched ('pace'): the call ends by max(end, launch + P) plus one grant and the kill;
        # - cleanup: P between the exit wait's grant being sized and dispatched after an in-time END ('exit'; the child stays alive 6 s): the call ends by
        #   max(end, END + P) plus one grant and the kill, never at END + P + the remainder read before the pause.
        # RED on 135b8197 (with the seam lines only): the exit wait granted the stale remainder after the pause (ended about 1 s per 1 s of P past the bound).
        stamp = self.case / "end-stamp.txt"
        pauses = [0, 600, 1200, 1800, 2400, 3000, 3600]
        children = {
            "launch": self.fake("Say READY; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(8000)"),
            "pace": self.fake("Say READY; Say FILE 'exe a.exe'; [Threading.Thread]::Sleep(8000)"),
            "exit": self.fake(f"Say READY; Say END 0; [IO.File]::WriteAllText({q(stamp)}, [string][Diagnostics.Stopwatch]::GetTimestamp()); [Threading.Thread]::Sleep(6000); exit 0"),
        }
        cases = ", ".join(f"@('{phase}', {q(child)})" for phase, child in children.items())
        body = (
            "$items = @(@{ label = 'packageZip'; name = 'example-pkg.zip'; path = 'unused'; sha = 'unused' }); $freq = [double][Diagnostics.Stopwatch]::Frequency\n"
            f"foreach ($case in @({cases})) {{ foreach ($p in @({', '.join(str(p) for p in pauses)})) {{\n"
            f"  if (Test-Path -LiteralPath {q(stamp)}) {{ Remove-Item -LiteralPath {q(stamp)} }}\n"
            "  & (Get-Module VenueChain) { param($f, $ph, $ms) $script:VenueTestArtifactHashChildPath = $f; $script:VenueTestPreBeginDelayMs = 0; $script:VenueTestPreDispatchDelayMs = 0\n"
            "    if ($ph -ceq 'launch') { $script:VenueTestPreBeginDelayMs = $ms } else { $script:VenueTestPreDispatchTag = $ph; $script:VenueTestPreDispatchDelayMs = $ms } } $case[1] $case[0] $p\n"
            "  $c0 = [Diagnostics.Stopwatch]::GetTimestamp(); $clock = [Diagnostics.Stopwatch]::StartNew(); $end = $clock.Elapsed.TotalSeconds + 3.0\n"
            "  $r = & (Get-Module VenueChain) { param($c, $i, $e) Invoke-VenueArtifactHashChild -Items $i -Clock $c -EndSec $e -StallSec 30 -TimeoutSec 10 } $clock $items $end\n"
            "  $sec = $clock.Elapsed.TotalSeconds\n"
            f"  $t0 = $(if (Test-Path -LiteralPath {q(stamp)}) {{ ([double][long](Get-Content -LiteralPath {q(stamp)} -Raw) - $c0) / $freq }} else {{ -1 }})\n"
            f"  'SWEEP ' + $case[0] + ' ' + $p + ' ' + $sec.ToString('0.000', {SEC}) + ' ' + $t0.ToString('0.000', {SEC}) + ' ' + $end.ToString('0.000', {SEC}) + ' pid=' + $r.childPid + ' err=' + $r.error\n"
            "} }")
        out = self.run_ps(body)
        rows = re.findall(r"^SWEEP (\w+) (\d+) ([0-9.]+) (-?[0-9.]+) ([0-9.]+) pid=(\d*) err=(.*)$", out, re.M)
        self.assertEqual(len(rows), 3 * len(pauses), out)
        slack = 0.45   # one grant (50 ms), the kill and its confirmation, the result
        bad = []
        for phase, p, sec, t0, end, pid, err in rows:
            pause, sec, t0, end = int(p) / 1000.0, float(sec), float(t0), float(end)
            if phase == "launch":
                if pause > end - 1.0 + 0.2 and pid:
                    bad.append(("a child started with under the floor left", phase, p, sec, pid, err))
                if sec > max(end, pause) + slack:
                    bad.append(("launch overshoot", phase, p, sec))
            elif phase == "pace":
                if sec > max(end, pause + 1.0) + slack:
                    bad.append(("pace overshoot", phase, p, sec))
            else:
                if t0 < 0:
                    bad.append(("no END was sent", phase, p, sec, err))
                elif sec > max(end, t0 + pause) + slack:
                    bad.append(("exit wait granted time its target had spent", phase, p, sec, t0))
        self.assertEqual(bad, [], out)

    # ---- r13 (adversary-2a5e10d2.json A1-A6, pass 23 on 2a5e10d2, all introduced and major), RED on 2a5e10d2 ----

    # the child's clock is the waiter's: $req.startTs is the launch tick, so a fake child can place each line at an instant of the waiter's own timeline
    AT = "$f = [double][Diagnostics.Stopwatch]::Frequency; function At([double]$s) { [long]$req.startTs + [long]($s * $f) }; function Till([long]$x) { while ([Diagnostics.Stopwatch]::GetTimestamp() -le $x) { [Threading.Thread]::Sleep(5) } }; "
    # r16: lines the child sends at one instant go out in ONE pipe write (Burst), so the waiter's one read takes them together. Written one by one, a loaded host can
    # complete the waiter's next async read after its drain looked (the drain-freshness row of VENUE-PLAN-CHECK-HASH-TIMEOUT-HARDENING-1), and a stall would be judged
    # at READY's interval with the lines still in the pipe: a different input from the one each row names.
    BURST = "function Burst([string[]]$l) { $o.Write(($l -join [string][char]10) + [string][char]10) }; "

    def test_r13_a1_a_line_delivered_past_its_interval_never_survives_a_stall_judged_before_its_halt(self) -> None:
        # A1, scaled (stall 1.5 s, end 30 s; times from the launch): READY and FILE stamped t0 = 2 s, a MISSING stamped t0 + 1 tick and delivered at t0 + 1.8 s (past the
        # interval's end at t0 + 1.5 s), its 'HALT late t0 d' written at 5 s. The waiter is away until 4.4 s: it reads the MISSING, then judges the stall on its own read
        # while the HALT is still pending. The stall keeps only the lines stamped at or before t0. RED on 2a5e10d2: the late MISSING entered the typed lines and the stall
        # was judged from its replacement stamp (BUILD_ARTIFACT_MISSING, not SHARE_UNREACHABLE).
        child = (self.AT + self.BURST + '$t0 = At 2.0; Till $t0; Burst @("$t0 READY", "$t0 FILE packageZip z.zip"); $d = $t0 + [long]($req.stallTicks * 1.2); Till $d; '
                 "Say LINE MISSING:packageZip:z.zip ($t0 + 1); Till (At 5.0); Say HALT ('late ' + $t0 + ' ' + $d); [Threading.Thread]::Sleep(20000)")
        # r16 (sol r15 B1): NO pre-stop delay (r15 held the kill 1 s so the HALT was in the pipe): termination is requested at the 4.4 s decision, before the 5 s HALT
        # exists, and the MISSING, unconfirmed, is still not evidence. RED on 41fe1165: PARTIAL=[MISSING:packageZip:z.zip].
        out = self.direct(child, 1.5, "30", 30, seams="$script:VenueTestPreWaitDelayMs = 4400", tail=self.STALL_TAIL)
        self.assertIn("STALLED=True ON=[packageZip z.zip] PARTIAL=[] ERR=", out, out)

    def test_r13_a1_a_timely_line_read_late_by_a_slow_waiter_keeps_its_typed_refusal(self) -> None:
        # A1's contrast (the r7 p12 A3 rule): the same slow waiter and a MISSING delivered in time, then a real stall with no HALT: the MISSING stays.
        # r16 (sol r15 B1): the MISSING is CONFIRMED by the child's next lines (the real child writes the next file's FILE right after a MISSING, with no I/O between),
        # and the stall comes in the DLL's lookup. A MISSING with no later line is, at a kill before any HALT, the same input as A1's late one (above), so it is not kept.
        child = self.AT + self.BURST + self.R16_CONFIRMED
        out = self.direct(child, 1.5, "30", 30, seams="$script:VenueTestPreWaitDelayMs = 4400", tail=self.STALL_TAIL)
        self.assertIn("STALLED=True ON=[dll d.dll] PARTIAL=[MISSING:packageZip:z.zip] ERR=", out, out)

    def test_r13_a1_a_healthy_hash_read_late_by_a_slow_waiter_still_answers(self) -> None:
        # A1's contrast: the same slow waiter (away until 6 s) and a child that answers at once and exits 0: the rollback touches only refusals, so it answers.
        child = "Say READY; Say FILE 'packageZip z.zip'; Say READ 4099; Say READ 0; Say END 0; exit 0"
        out = self.direct(child, 1.5, "30", 30, seams="$script:VenueTestPreWaitDelayMs = 6000", tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=True ERR=", out, out)

    def test_r13_a2_a_fail_whose_halt_comes_just_past_the_end_is_the_earlier_stall_with_its_timely_lines(self) -> None:
        # A2, scaled (stall 1 s, end 6 s; times from the launch): a ZIP MISSING and the DLL's FILE stamped t0 = 2 s, FAIL stamped t0 + 1 tick and delivered at t0 + 1.5 s
        # (past the DLL's interval, which ended at t0 + 1 s, before the end), its HALT written 0.1 s past the end. The waiter is away until 4.5 s, so it SAW that interval
        # expire and reads the HALT past the end: the DLL stall, with the ZIP MISSING. RED on 2a5e10d2: the follow-up stopped at the end before the HALT, so the FAIL's
        # generic refusal dropped both the typed ZIP refusal and the DLL stall.
        child = (self.AT + self.BURST + '$t0 = At 2.0; Till $t0; Burst @("$t0 READY", "$t0 FILE packageZip z.zip", "$t0 LINE MISSING:packageZip:z.zip", "$t0 FILE dll d.dll"); '
                 "$d = $t0 + [long]($req.stallTicks * 1.5); Till $d; Say FAIL 'sharing violation' ($t0 + 1); Till ([long]$req.endTs + [long](0.1 * $f)); "
                 "Say HALT ('late ' + $t0 + ' ' + $d); exit 1")
        # r16 (sol r15 B1): NO pre-stop delay (r15 held the kill 2 s so the HALT was in the pipe): the FAIL decides at 4.5 s, termination is requested then, before the
        # HALT exists, and the unconfirmed FAIL resolves to the DLL stall with the timely MISSING. RED on 41fe1165: the FAIL's generic refusal.
        out = self.direct(child, 1, "$clock.Elapsed.TotalSeconds + 6.0", 30, seams="$script:VenueTestPreWaitDelayMs = 4500", tail=self.STALL_TAIL)
        self.assertIn("STALLED=True ON=[dll d.dll] PARTIAL=[MISSING:packageZip:z.zip] ERR=", out, out)

    def test_r13_a3_an_exit_seen_past_its_5_s_target_does_not_answer(self) -> None:
        # A3, scaled: END 0 at once, the exit target 300 ms (VenueTestExitLeftMs), the child exits 0 about 400 ms after END, and the exit wait's first grant is dispatched
        # 1.5 s late ('exit'): the exit it returns was seen past the target. RED on 2a5e10d2: only the hash end was checked, so it answered.
        out = self.direct("Say READY; Say END 0; [Threading.Thread]::Sleep(400); exit 0", 30, "30", 30,
                          seams="$script:VenueTestExitLeftMs = 300; $script:VenueTestPreDispatchTag = 'exit'; $script:VenueTestPreDispatchDelayMs = 1500",
                          tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=False ERR=", out, out)
        # its contrast: the same child, no late dispatch, a 5 s target: answered
        out = self.direct("Say READY; Say END 0; [Threading.Thread]::Sleep(400); exit 0", 30, "30", 30, tail="'ANSWERED=' + $r.answered + ' ERR=' + $r.error")
        self.assertIn("ANSWERED=True ERR=", out, out)

    def test_r13_a3_timing_sweep_the_exit_answers_only_when_seen_inside_its_target(self) -> None:
        # TIMING_SWEEP (A3): the exit target T = 300 ms (VenueTestExitLeftMs); the exit wait's first grant dispatched P late ('exit'), P = 0 .. 900 ms in 150 ms steps;
        # the child exits D after END, D = 0 (fast) or 600 ms (slow). An exit can be SEEN only at or after P, so: P past T + 150 ms never answers; D = 600 ms never
        # answers (its exit is past T whatever P is); P = 0 with D = 0 answers. RED on 2a5e10d2: every P with D = 0 answered (only the hash end was checked).
        pauses = [0, 150, 300, 450, 600, 750, 900]
        kids = {0: self.fake("Say READY; Say END 0; exit 0"), 600: self.fake("Say READY; Say END 0; [Threading.Thread]::Sleep(600); exit 0")}
        cases = ", ".join(f"@({d}, {q(k)})" for d, k in kids.items())
        body = (
            "$items = @(@{ label = 'packageZip'; name = 'example-pkg.zip'; path = 'unused'; sha = 'unused' })\n"
            f"foreach ($case in @({cases})) {{ foreach ($p in @({', '.join(str(p) for p in pauses)})) {{\n"
            "  & (Get-Module VenueChain) { param($f, $ms) $script:VenueTestArtifactHashChildPath = $f; $script:VenueTestExitLeftMs = 300; $script:VenueTestPreDispatchTag = 'exit'\n"
            "    $script:VenueTestPreDispatchDelayMs = $ms } $case[1] $p\n"
            "  $clock = [Diagnostics.Stopwatch]::StartNew()\n"
            "  $r = & (Get-Module VenueChain) { param($c, $i) Invoke-VenueArtifactHashChild -Items $i -Clock $c -EndSec 30 -StallSec 30 -TimeoutSec 30 } $clock $items\n"
            "  'XSWEEP ' + $case[0] + ' ' + $p + ' ' + $r.answered\n"
            "} }")
        out = self.run_ps(body)
        rows = re.findall(r"^XSWEEP (\d+) (\d+) (True|False)$", out, re.M)
        self.assertEqual(len(rows), 2 * len(pauses), out)
        bad = []
        for d, p, answered in rows:
            d, p, answered = int(d), int(p), answered == "True"
            if answered and (p > 450 - 1 or d == 600):
                bad.append(("answered with the exit seen past its target", d, p))
            if d == 0 and p == 0 and not answered:
                bad.append(("a fast exit inside its target did not answer", d, p))
        self.assertEqual(bad, [], out)

    def test_r13_a4_a5_every_cleanup_target_is_one_tick_and_every_grant_is_sized_at_its_dispatch(self) -> None:
        # A4 (DualVenueRunner.psm1 native failure cleanup): the exit wait ran one grant of a remainder read before its dispatch; A5 (the waiter's fallback kill): the target
        # was projected from a counter read and a LATER elapsed read, so a pause between them moved it earlier. Both are now one target tick with bounded grants.
        # RED on 2a5e10d2: WaitForExit([int][Math]::Ceiling($cleanupLeftMs)) and the $kc.Elapsed projection were both there.
        runner = (MODULE.parent / "DualVenueRunner.psm1").read_text(encoding="utf-8")
        self.assertNotIn("WaitForExit([int][Math]::Ceiling($cleanupLeftMs))", runner)
        self.assertIn("$cleanupEndTs = $failedTs + [long][Math]::Floor(5.0 * [System.Diagnostics.Stopwatch]::Frequency)", runner)
        # r14 (hosted heavy 1/23, run 47605847974): the first operand is a typed double, so the dual-venue Min/Max overload scanner reads it as one
        self.assertIn("$grantMs = [int][Math]::Ceiling([Math]::Min([double]$cleanupLeftMs, 50.0))", runner)
        chain = MODULE.read_text(encoding="utf-8")
        self.assertNotIn("$kc.Elapsed", chain)
        self.assertIn("$killEndTs = $kcTs + [long][Math]::Floor(5.0 * $freq)", chain)
        self.assertIn("if ([Diagnostics.Stopwatch]::GetTimestamp() -gt $killEndTs) { $ok = $false }", chain)

    # ---- r15 (sol r14 B1 on 5c5a210c): termination is requested AT the decided verdict; no trailing pipe wait runs before it ----

    # the kill's request tick, the waiter's last accepted tick + its stall ticks, and its end, each in seconds from the launch (the module seam VenueTestKillLog)
    KILL_ON = "& (Get-Module VenueChain) { $script:VenueTestKillLogOn = $true; $script:VenueTestKillLog = $null }\n"
    KILL_AT = ("$(& { $kl = & (Get-Module VenueChain) { $script:VenueTestKillLog }; $kf = [double][Diagnostics.Stopwatch]::Frequency; "
               "if ($null -eq $kl) { 'KILLAT=none' } else { 'KILLAT=' + (([double]$kl[0] - [double]$kl[1]) / $kf).ToString('0.000', " + SEC + ") + "
               "' STALLAT=' + ((([double]$kl[2] + [double]$kl[3]) - [double]$kl[1]) / $kf).ToString('0.000', " + SEC + ") + "
               "' ENDAT=' + (([double]$kl[4] - [double]$kl[1]) / $kf).ToString('0.000', " + SEC + ") } })")
    KILL_RE = r"KILLAT=([0-9.]+) STALLAT=(-?[0-9.]+) ENDAT=([0-9.]+)"

    def test_r15_b1_sol_row_a_stall_requests_termination_when_it_is_decided(self) -> None:
        # sol r14 B1, its own scaled rows (the card's 60 s stall / 300 s end become a 1 s and a 2 s stall / 25 s end): a valid staged manifest, and the REAL child emits
        # READY and then stays silent for 9 s (the preflight delay seam, -TestArtifactDelayMs). The stall is decided at READY + the stall bound, and termination is requested
        # right then: the kill's request tick is within 0.5 s of that instant (one 50 ms grant and the loop), never after a further pipe wait. RED on 5c5a210c (with the
        # seam line only): a fresh 2 s pipe wait ran first (sol measured the refusal 3.54 s and 4.43 s into the hash).
        for stall in (1, 2):
            with self.subTest(stall=stall):
                out = self.manifest(self.stage(f"r15-sol-{stall}"), f"-TimeoutSec 30 -ArtifactTimeoutSec 25 -ArtifactStallSec {stall} -TestArtifactDelayMs 9000",
                                    seams=self.KILL_ON, tail="'STATE=' + $r.state + ' STALL=[' + $r.artifactStall + '] ' + " + self.KILL_AT + " + ' ERR=' + $r.error")
                self.assertIn("STATE=UNREACHABLE STALL=[", out, out)
                m = re.search(self.KILL_RE, out)
                self.assertIsNotNone(m, out)
                kill_at, stall_at = float(m.group(1)), float(m.group(2))
                self.assertGreaterEqual(kill_at, stall_at, out)
                self.assertLessEqual(kill_at - stall_at, 0.5, f"termination was requested {kill_at - stall_at:.3f} s after the stall was decided: {out}")

    def test_r15_b1_timing_sweep_every_trail_branch_requests_termination_at_its_decision(self) -> None:
        # TIMING_SWEEP (sol r14 B1 and the five trail branches it names): each verdict is decided at a known instant D of the waiter's timeline (seconds from the launch),
        # the child stays alive and silent after it, and termination must be requested within 0.5 s of D (one 50 ms grant and the loop), whatever the stall S and the end E:
        # - stall: READY at 1.5 s, then silence; S = 0.5, 1, 2, 3 s, E = 25 s: D = 1.5 + S (the waiter's own read);
        # - fail: READY and FAIL at 1.5 s, then the child hangs; S = 1, 3 s: D = 1.5 (the FAIL is read);
        # - noexit: READY and END 0 at 1.5 s, then the child hangs; the exit target 0.3 s (VenueTestExitLeftMs): D = 1.8;
        # - late: READY at 1.5 s and a FILE stamped one tick past the end; S = 30 s, E = 3, 5 s: D = 1.5;
        # - end (the control: its trailing read was already capped at the end, so it is GREEN before the fix too): READY at 1.5 s, silence, S = 30 s, E = 3, 4 s: D = E.
        # RED on 5c5a210c (with the seam line only): stall, fail and noexit requested termination 2 s after D, late E - 1.5 s after it.
        # each line carries its REAL write tick (a child started late on a loaded host writes them later, never stamped earlier than it wrote them), so D is taken from
        # READY's own tick R (the kill log's last accepted tick): stall D = R + S, fail and late D = R, noexit D = R + 0.3 s
        kids = {
            "stall": self.fake(self.AT + "Till (At 1.5); Say READY; [Threading.Thread]::Sleep(30000)"),
            "fail": self.fake(self.AT + "Till (At 1.5); Say READY; Say FAIL 'sharing violation'; [Threading.Thread]::Sleep(30000)"),
            "noexit": self.fake(self.AT + "Till (At 1.5); Say READY; Say END 0; [Threading.Thread]::Sleep(30000)"),
            "late": self.fake(self.AT + "Till (At 1.5); Say READY; Say FILE 'exe a.exe' ([long]$req.endTs + 1); [Threading.Thread]::Sleep(30000)"),
        }
        kids["end"] = kids["stall"]
        # (branch, S, E, exit target ms)
        cases = [("stall", 0.5, 25, 0), ("stall", 1, 25, 0), ("stall", 2, 25, 0), ("stall", 3, 25, 0), ("fail", 1, 25, 0), ("fail", 3, 25, 0), ("noexit", 30, 25, 300),
                 ("late", 30, 3, 0), ("late", 30, 5, 0), ("end", 30, 3, 0), ("end", 30, 4, 0)]
        rows_ps = ", ".join(f"@('{b}', {q(kids[b])}, {s}, {e}, {x})" for b, s, e, x in cases)
        body = (
            "$items = @(@{ label = 'packageZip'; name = 'example-pkg.zip'; path = 'unused'; sha = 'unused' })\n"
            f"foreach ($case in @({rows_ps})) {{\n"
            "  & (Get-Module VenueChain) { param($f, $x) $script:VenueTestArtifactHashChildPath = $f; $script:VenueTestExitLeftMs = $x; $script:VenueTestKillLogOn = $true\n"
            "    $script:VenueTestKillLog = $null } $case[1] $case[4]\n"
            "  $clock = [Diagnostics.Stopwatch]::StartNew()\n"
            "  $r = & (Get-Module VenueChain) { param($c, $i, $s, $e) Invoke-VenueArtifactHashChild -Items $i -Clock $c -EndSec $e -StallSec $s -TimeoutSec 30 } $clock $items $case[2] $case[3]\n"
            "  'TSWEEP ' + $case[0] + ' ' + $case[2] + ' ' + $case[3] + ' ' + " + self.KILL_AT + " + ' ERR=' + $r.error\n"
            "}\n"
            "& (Get-Module VenueChain) { $script:VenueTestExitLeftMs = 0; $script:VenueTestKillLogOn = $false }")
        out = self.run_ps(body)
        rows = re.findall(r"^TSWEEP (\w+) ([0-9.]+) ([0-9.]+) " + self.KILL_RE + r" ERR=(.*)$", out, re.M)
        self.assertEqual(len(rows), len(cases), out)
        bad = []
        for branch, s, e, kill_at, stall_at, end_at, err in rows:
            kill_at, stall_at, end_at = float(kill_at), float(stall_at), float(end_at)
            ready_at = stall_at - float(s)
            decided = {"stall": stall_at, "fail": ready_at, "noexit": ready_at + 0.3, "late": ready_at, "end": end_at}[branch]
            if kill_at - decided > 0.5:
                bad.append(("termination requested late", branch, s, e, round(kill_at - decided, 3), err))
            if kill_at < decided - 0.05:
                bad.append(("termination before the decision's instant", branch, s, e, kill_at, decided, err))
        self.assertEqual(bad, [], out)

    # ---- r16 (sol r15 B1 on 41fe1165): a line the child had not yet confirmed is never final evidence when termination came before its correction ----

    # the plan's refusal code for a Get-VenueStagedBuildManifest result, as Invoke-VenueLeaseBatch.ps1 decides it (artifactsUnhashed: SHARE_UNREACHABLE; else the
    # artifactProblem's first word), with the stall it names
    PLAN_TAIL = ("'PLAN=' + $(if ($r.artifactsUnhashed) { 'SHARE_UNREACHABLE' } elseif ($r.artifactProblem) { ([string]$r.artifactProblem -split ' ', 2)[0] } else { 'NONE' }) + "
                 "' STALL=[' + $r.artifactStall + '] ERR=' + $r.error")
    # sol r15's catalogue rows (times from the launch, no pre-stop delay): READY and FILE stamped t0 = 2 s; the child is descheduled between its late line and its HALT
    # (each body runs after AT and BURST; the lines of one instant go out in one Burst)
    R16_LATE_MISSING = ('$t0 = At 2.0; Till $t0; Burst @("$t0 READY", "$t0 FILE packageZip z.zip"); $d = $t0 + [long]($req.stallTicks * 1.2); Till $d; '
                        "Say LINE MISSING:packageZip:z.zip ($t0 + 1); Till (At {halt}); Say HALT ('late ' + $t0 + ' ' + $d); [Threading.Thread]::Sleep(20000)")
    R16_LATE_FAIL = ('$t0 = At 2.0; Till $t0; Burst @("$t0 READY", "$t0 FILE packageZip z.zip", "$t0 LINE MISSING:packageZip:z.zip", "$t0 FILE dll d.dll"); '
                     "$d = $t0 + [long]($req.stallTicks * 1.5); Till $d; Say FAIL 'sharing violation' ($t0 + 1); Till (At {halt}); Say HALT ('late ' + $t0 + ' ' + $d); exit 1")
    # the contrast: a timely MISSING the child CONFIRMED by writing its next lines (the real child writes the next FILE right after a MISSING, with no I/O between)
    R16_CONFIRMED = ('$t0 = At 2.0; Till $t0; Burst @("$t0 READY", "$t0 FILE packageZip z.zip", "$($t0 + 1) LINE MISSING:packageZip:z.zip", "$($t0 + 2) FILE dll d.dll", '
                     '"$($t0 + 3) STEP lookup"); [Threading.Thread]::Sleep(20000)')

    def test_r16_b1_a_late_missing_killed_before_its_halt_is_share_unreachable(self) -> None:
        # sol r15 B1, its row: stall 1.5 s, end 30 s; READY/FILE at 2.0 s, MISSING stamped one tick later and delivered at 3.8 s (past the interval's end at 3.5 s), the
        # waiter resumes at 4.4 s, the HALT is due at 5.0 s, and NO pre-stop delay: termination is requested at the 4.4 s decision, before the HALT exists. The MISSING was
        # read after the waiter saw its interval expire and nothing of the child confirmed it, so it is not evidence: SHARE_UNREACHABLE (r14's code). RED on 41fe1165:
        # the late MISSING was kept and the plan refused BUILD_ARTIFACT_MISSING.
        child = self.fake(self.AT + self.BURST + self.R16_LATE_MISSING.format(halt="5.0"))
        out = self.manifest(self.stage("r16-late-missing"), "-TimeoutSec 30 -ArtifactTimeoutSec 30 -ArtifactStallSec 1.5",
                            seams=f"& (Get-Module VenueChain) {{ $script:VenueTestArtifactHashChildPath = {q(child)}; $script:VenueTestPreWaitDelayMs = 4400 }}\n",
                            tail=self.PLAN_TAIL)
        self.assertIn("PLAN=SHARE_UNREACHABLE STALL=[packageZip z.zip] ERR=", out, out)

    def test_r16_b1_a_late_fail_killed_before_its_halt_keeps_the_timely_missing(self) -> None:
        # sol r15 B1, the FAIL sibling: stall 1 s; a timely ZIP MISSING and the DLL's FILE at 2.0 s, FAIL stamped one tick later and delivered at 3.5 s (past the DLL's
        # interval at 3.0 s), the waiter decides on the FAIL at 4.5 s, the HALT is due at 6.1 s, no pre-stop delay. The FAIL is unconfirmed, so the verdict is the DLL
        # stall the waiter saw, with the timely MISSING: BUILD_ARTIFACT_MISSING (r14's code). RED on 41fe1165: the FAIL's generic refusal (SHARE_UNREACHABLE).
        child = self.fake(self.AT + self.BURST + self.R16_LATE_FAIL.format(halt="6.1"))
        out = self.manifest(self.stage("r16-late-fail"), "-TimeoutSec 30 -ArtifactTimeoutSec 30 -ArtifactStallSec 1",
                            seams=f"& (Get-Module VenueChain) {{ $script:VenueTestArtifactHashChildPath = {q(child)}; $script:VenueTestPreWaitDelayMs = 4500 }}\n",
                            tail=self.PLAN_TAIL)
        self.assertIn("PLAN=BUILD_ARTIFACT_MISSING STALL=[dll d.dll] ERR=", out, out)

    def test_r16_b1_sibling_a_late_ready_killed_before_its_halt_is_the_start_refusal(self) -> None:
        # sol r15 B1's class, the START interval (READY is measured against the launch + the start bound, r9 A1): start bound 2 s (stall 1 s + VenueArtifactChildStartSec
        # 1 s); READY stamped 0.5 s and delivered at 2.5 s, its 'HALT late <launch> <d>' due at 5 s; the waiter resumes at 3 s and requests termination at its decision.
        # The READY is unconfirmed, so the hash never started: the start refusal, never a stall of a hash judged to have started. RED on 41fe1165: a stall on the file.
        child = (self.AT + "$r0 = At 0.5; $d = At 2.5; Till $d; Say READY '' $r0; Till (At 5.0); Say HALT ('late ' + [long]$req.startTs + ' ' + $d); [Threading.Thread]::Sleep(20000)")
        out = self.direct(child, 1, "30", 30, seams="$script:VenueArtifactChildStartSec = 1.0; $script:VenueTestPreWaitDelayMs = 3000", tail=self.STALL_TAIL)
        self.assertIn("STALLED=False ON=[] PARTIAL=[] ERR=the hash child did not start in 2 s (no READY line)", out, out)

    def test_r16_a1_a_line_delivered_after_the_drains_sample_is_still_a_candidate(self) -> None:
        # adversary-1ef01cab.json A1, scaled (stall 1.5 s, times from the launch): READY, FILE and MISSING stamped 0.5 s (the FILE interval ends at 2.0 s) and delivered
        # together at 3.8 s; the HALT is due at 6.5 s. The waiter samples its counter at 1.5 s (before that interval's end) and is then held 2.5 s before its drain
        # (VenueTestWaiterJudgeDelayMs), so the drain reads the lines at 4.0 s with a sample that never saw the interval expire. They were read past it, so they are
        # candidates; the stall comes at the kill before the HALT: no typed line. RED on 1ef01cab: the drain's stale sample kept the MISSING.
        child = (self.AT + self.BURST + '$r0 = At 0.5; Till (At 3.8); Burst @("$r0 READY", "$r0 FILE packageZip z.zip", "$($r0 + 1) LINE MISSING:packageZip:z.zip"); '
                 "Till (At 6.5); Say HALT ('late ' + $r0 + ' ' + (At 3.8)); [Threading.Thread]::Sleep(20000)")
        out = self.direct(child, 1.5, "30", 30, item="packageZip z.zip", seams="$script:VenueTestPreWaitDelayMs = 1500; $script:VenueTestWaiterJudgeDelayMs = 2500", tail=self.STALL_TAIL)
        self.assertIn("STALLED=True ON=[packageZip z.zip] PARTIAL=[] ERR=", out, out)

    def r16_sweep(self, cases: list[tuple[str, str, float, int, str]], pump: bool = False) -> list[tuple[str, ...]]:
        # each case (row, child body, stall S, waiter resume W ms, HALT instant H s): the waiter is away W ms after the launch (VenueTestPreWaitDelayMs), end 30 s
        # r17: pump=True first waits for the line pump (compiled with the job type) and prints PUMPREADY, so every row reads the child's output through it
        rows_ps = ", ".join(f"@('{row}', {q(self.fake(self.AT + self.BURST + body))}, {s}, {w}, '{h}')" for row, body, s, w, h in cases)
        body = (
            (self.PUMP_WAIT if pump else "")
            + "$items = @(@{ label = 'packageZip'; name = 'z.zip'; path = 'unused'; sha = 'unused' })\n"
            f"foreach ($case in @({rows_ps})) {{\n"
            "  & (Get-Module VenueChain) { param($f, $w) $script:VenueTestArtifactHashChildPath = $f; $script:VenueTestPreWaitDelayMs = $w; $script:VenueTestKillLogOn = $true\n"
            "    $script:VenueTestKillLog = $null } $case[1] $case[3]\n"
            "  $clock = [Diagnostics.Stopwatch]::StartNew()\n"
            "  $r = & (Get-Module VenueChain) { param($c, $i, $s) Invoke-VenueArtifactHashChild -Items $i -Clock $c -EndSec 30 -StallSec $s -TimeoutSec 30 } $clock $items $case[2]\n"
            "  'R16SWEEP ' + $case[0] + ' ' + $case[3] + ' ' + $case[4] + ' ' + " + self.KILL_AT + " + ' STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] PARTIAL=[' + "
            "(@($r.partial) -join ',') + '] ERR=' + $r.error\n"
            # r17 (adversary-d9471d92.json A8): whether THIS row's call read its output through the pump (the waiter's own record, not the type's presence)
            "  'R17PUMPED=' + (& (Get-Module VenueChain) { [bool]$script:VenueTestLastReadPumped })\n"
            "}\n"
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 0; $script:VenueTestKillLogOn = $false }")
        out = self.run_ps(body)
        self.last_sweep_out = out
        rows = re.findall(r"^R16SWEEP (\w+) (\d+) ([0-9.]+) " + self.KILL_RE + r" (STALLED=\w+ ON=\[[^\]]*\] PARTIAL=\[[^\]]*\]) ERR=(.*)$", out, re.M)
        self.assertEqual(len(rows), len(cases), out)
        return rows

    def r16_judge(self, rows: list[tuple[str, ...]], want: dict[str, str]) -> list[tuple[object, ...]]:
        # every row: its typed result, and termination requested within 0.5 s of the decision (the later of the waiter's resume and the interval's instant)
        bad: list[tuple[object, ...]] = []
        for row, w, h, kill_at, stall_at, _end_at, got, err in rows:
            if got != want[row]:
                bad.append(("evidence", row, w, h, got, err))
            decided = max(int(w) / 1000.0, float(stall_at))
            if float(kill_at) - decided > 0.5:
                bad.append(("termination requested late", row, w, h, round(float(kill_at) - decided, 3)))
        return bad

    def test_r16_b1_timing_sweep_a_late_missing_never_survives_a_kill_before_its_halt(self) -> None:
        # TIMING_SWEEP (sol r15 B1, the MISSING row): the late MISSING (delivered 3.8 s, interval end 3.5 s) against the waiter's resume W = 3.0 (the waiter decides
        # the stall at 3.5 s itself, before the MISSING is written), 3.9, 4.4, 5.5 s and the HALT's write H = 4.2 s and 6.5 s (before and after each decision).
        # Every point: the stall on the ZIP with no typed line. RED on 41fe1165 at every point whose HALT comes after the kill (W 3.9/4.4 with H 4.2/6.5, W 5.5 with H 6.5).
        cases = [("missing", self.R16_LATE_MISSING.format(halt=h), 1.5, w, h) for w in (3000, 3900, 4400, 5500) for h in ("4.2", "6.5")]
        rows = self.r16_sweep(cases)
        self.assertEqual(self.r16_judge(rows, {"missing": "STALLED=True ON=[packageZip z.zip] PARTIAL=[]"}), [], rows)

    def test_r16_b1_timing_sweep_a_late_fail_and_a_confirmed_missing(self) -> None:
        # TIMING_SWEEP (sol r15 B1, the FAIL sibling and the contrast): the late FAIL (delivered 3.5 s, the DLL interval's end 3.0 s, stall 1 s) against W = 2.8 s
        # (the stall decided at 3.0 s, before the FAIL is written), 3.7, 4.5 s and H = 4.0 s and 6.1 s: always the DLL stall with the timely ZIP MISSING. The contrast,
        # a timely MISSING the child confirmed with its next FILE and STEP lines (stall 1.5 s), against W = 3.0, 4.4, 5.5 s: the DLL stall with the MISSING kept (a slow
        # waiter never drops a CONFIRMED timely line). RED on 41fe1165 at the FAIL points whose HALT comes after the kill (W 3.7/4.5 with H 4.0/6.1).
        cases = [("fail", self.R16_LATE_FAIL.format(halt=h), 1, w, h) for w in (2800, 3700, 4500) for h in ("4.0", "6.1")]
        cases += [("confirmed", self.R16_CONFIRMED, 1.5, w, "0") for w in (3000, 4400, 5500)]
        rows = self.r16_sweep(cases)
        want = {"fail": "STALLED=True ON=[dll d.dll] PARTIAL=[MISSING:packageZip:z.zip]", "confirmed": "STALLED=True ON=[dll d.dll] PARTIAL=[MISSING:packageZip:z.zip]"}
        self.assertEqual(self.r16_judge(rows, want), [], rows)

    # ---- r17 (sol r16 B1 on f2beb1ab): a timely MISSING or MISMATCH the waiter reads late, with termination before the child's next line, stays evidence ----

    # the line pump (MlvVenueLinePump) is compiled with the job type, off the call path: PUMP_SEAM (module scope) starts that compile and waits for it; PUMP_WAIT does the
    # same from the top level and prints PUMPREADY; PUMP_TAIL prints it after a direct call
    # (adversary-0d01f992.json A4) it waits for the background compile itself to finish, not for one type: the pump is its own Add-Type, after the job's
    PUMP_SEAM = ("[void](Start-VenueBoundedJobCompile); $pw = [Diagnostics.Stopwatch]::StartNew(); "
                 "while ($null -ne $script:VenueBoundedJobCompile -and -not $script:VenueBoundedJobCompile.async.IsCompleted -and $pw.Elapsed.TotalSeconds -lt 120) "
                 "{ [Threading.Thread]::Sleep(50) }; ")
    PUMP_WAIT = "& (Get-Module VenueChain) { " + PUMP_SEAM + "}\n'PUMPREADY=' + [bool]('MlvVenueLinePump' -as [type])\n"
    # r17 (adversary-d9471d92.json A8): PUMPED is the waiter's own record that the call read through the pump (a type that exists proves nothing about the route taken)
    PUMP_TAIL = " + ' PUMPED=' + (& (Get-Module VenueChain) { [bool]$script:VenueTestLastReadPumped })"

    def assert_every_row_pumped(self, n: int) -> None:
        self.assertEqual(self.last_sweep_out.count("R17PUMPED=True"), n, self.last_sweep_out)
    # sol r16 B1's row: READY and FILE stamped t0 = 2 s, the MISSING stamped and written at {m} s (inside the FILE's interval, which ends at t0 + the stall), and the child
    # then pauses before its next line (no HALT: nothing was delivered late)
    R17_TIMELY_MISSING = ('$t0 = At 2.0; Till $t0; Burst @("$t0 READY", "$t0 FILE packageZip z.zip"); Till (At {m}); Say LINE MISSING:packageZip:z.zip; '
                          '[Threading.Thread]::Sleep(20000)')

    def test_r17_b1_sol_row_a_timely_missing_read_late_before_the_childs_next_line_is_build_artifact_missing(self) -> None:
        # sol r16 B1, its catalogue row: stall 1.5 s, end 30 s; FILE at 2.000 s, the MISSING flushed at 2.011 s, the child pauses before its next line, the waiter resumes
        # at 4.4 s and requests termination at its 4.4 s stall decision. The MISSING was DELIVERED inside its interval (the pump received it at about 2.011 s), so it is
        # evidence however late the waiter's thread read it: BUILD_ARTIFACT_MISSING (r15's code). RED on f2beb1ab: r16 judged the delivery by the 4.4 s read and rolled the
        # MISSING back (SHARE_UNREACHABLE).
        child = self.fake(self.AT + self.BURST + self.R17_TIMELY_MISSING.format(m="2.011"))
        out = self.manifest(self.stage("r17-timely-missing"), "-TimeoutSec 30 -ArtifactTimeoutSec 30 -ArtifactStallSec 1.5",
                            seams=self.PUMP_WAIT + f"& (Get-Module VenueChain) {{ $script:VenueTestArtifactHashChildPath = {q(child)}; $script:VenueTestPreWaitDelayMs = 4400 }}\n",
                            tail=self.PLAN_TAIL + self.PUMP_TAIL)
        self.assertIn("PLAN=BUILD_ARTIFACT_MISSING STALL=[packageZip z.zip] ERR=", out, out)
        self.assertIn("PUMPED=True", out, out)

    def test_r17_a4_a_host_already_holding_an_older_job_type_still_reads_through_the_pump(self) -> None:
        # adversary-0d01f992.json A4: a long-lived host compiled MlvVenueBoundedJob before this module was reloaded (a stand-in build of it is loaded first), then runs
        # sol r16 B1's row. The pump is its own Add-Type, so it is still compiled and the timely MISSING stays: BUILD_ARTIFACT_MISSING, read through the pump. RED on
        # 0d01f992: the job type alone skipped the compile, the call fell back to the read tick (PUMPED=False) and rolled the MISSING back (SHARE_UNREACHABLE).
        child = self.fake(self.AT + self.BURST + self.R17_TIMELY_MISSING.format(m="2.011"))
        older = "Add-Type -TypeDefinition 'public static class MlvVenueBoundedJob { public static System.IntPtr Create() { return System.IntPtr.Zero; } }'\n"
        out = self.manifest(self.stage("r17-a4-older-job-type"), "-TimeoutSec 30 -ArtifactTimeoutSec 30 -ArtifactStallSec 1.5",
                            seams=older + self.PUMP_WAIT + f"& (Get-Module VenueChain) {{ $script:VenueTestArtifactHashChildPath = {q(child)}; $script:VenueTestPreWaitDelayMs = 4400 }}\n",
                            tail=self.PLAN_TAIL + self.PUMP_TAIL)
        self.assertIn("PLAN=BUILD_ARTIFACT_MISSING STALL=[packageZip z.zip] ERR=", out, out)
        self.assertIn("PUMPED=True", out, out)

    def test_r17_b1_sibling_a_timely_mismatch_after_its_reads_read_late_stays_evidence(self) -> None:
        # the MISMATCH sibling (a LINE right after a READ never confirms that READ, r16): STEP lookup, STEP open, READ 4099, READ 0 and the MISMATCH each written 0.2 s apart
        # from 2.2 s (every one inside its interval, stall 1.5 s), the child then pauses; the waiter resumes at 5.5 s. Every line was received in time, so none is a
        # candidate and the MISMATCH stays. RED on f2beb1ab: the READ 0, read at 5.5 s, was a candidate the MISMATCH could not confirm, and the rollback dropped it.
        child = (self.AT + self.BURST + '$t0 = At 2.0; Till $t0; Burst @("$t0 READY", "$t0 FILE packageZip z.zip"); Till (At 2.2); Say STEP lookup; Till (At 2.4); '
                 "Say STEP open; Till (At 2.6); Say READ 4099; Till (At 2.8); Say READ 0; Till (At 3.0); Say LINE MISMATCH:packageZip:z.zip:00; [Threading.Thread]::Sleep(20000)")
        out = self.direct(child, 1.5, "30", 30, item="packageZip z.zip", seams=self.PUMP_SEAM + "$script:VenueTestPreWaitDelayMs = 5500", tail=self.STALL_TAIL + self.PUMP_TAIL)
        self.assertIn("STALLED=True ON=[packageZip z.zip] PARTIAL=[MISMATCH:packageZip:z.zip:00] ERR=", out, out)
        self.assertIn("PUMPED=True", out, out)

    def test_r17_b1_timing_sweep_a_timely_missing_stays_and_a_late_one_never_survives_through_the_pump(self) -> None:
        # TIMING_SWEEP (sol r16 B1 against sol r15 B1, both read through the pump): stall 1.5 s, the FILE's interval ends at 3.5 s. The MISSING delivered at M = 2.011 s or
        # 3.3 s (timely, no HALT ever) or stamped at 2.0 s and delivered at 3.8 s (late, HALT at 6.5 s, after every kill), against the waiter's resume W = 3.0, 3.9, 4.4,
        # 5.5 s: timely is the ZIP stall WITH the MISSING, late the ZIP stall with no typed line, and termination is requested within 0.5 s of the decision at every point.
        # RED on f2beb1ab at every timely point the waiter reads past 3.5 s (W 3.9/4.4/5.5 with M 2.011/3.3).
        cases: list[tuple[str, str, float, int, str]] = []
        for w in (3000, 3900, 4400, 5500):
            cases += [("timely", self.R17_TIMELY_MISSING.format(m=m), 1.5, w, m) for m in ("2.011", "3.3")]
            cases.append(("late", self.R16_LATE_MISSING.format(halt="6.5"), 1.5, w, "6.5"))
        rows = self.r16_sweep(cases, pump=True)
        want = {"timely": "STALLED=True ON=[packageZip z.zip] PARTIAL=[MISSING:packageZip:z.zip]", "late": "STALLED=True ON=[packageZip z.zip] PARTIAL=[]"}
        self.assertEqual(self.r16_judge(rows, want), [], rows)
        self.assert_every_row_pumped(len(cases))

    def test_r17_the_r16_fail_and_confirmed_sweep_rows_hold_through_the_pump(self) -> None:
        # the r16 FAIL sweep and its confirmed contrast (test_r16_b1_timing_sweep_a_late_fail_and_a_confirmed_missing), every row read through the pump: the late FAIL is
        # received past the DLL's interval, so it is still a candidate (the DLL stall with the timely ZIP MISSING), and the confirmed MISSING stays
        cases = [("fail", self.R16_LATE_FAIL.format(halt=h), 1, w, h) for w in (2800, 3700, 4500) for h in ("4.0", "6.1")]
        cases += [("confirmed", self.R16_CONFIRMED, 1.5, w, "0") for w in (3000, 4400, 5500)]
        rows = self.r16_sweep(cases, pump=True)
        want = {"fail": "STALLED=True ON=[dll d.dll] PARTIAL=[MISSING:packageZip:z.zip]", "confirmed": "STALLED=True ON=[dll d.dll] PARTIAL=[MISSING:packageZip:z.zip]"}
        self.assertEqual(self.r16_judge(rows, want), [], rows)
        self.assert_every_row_pumped(len(cases))

    def test_r17_the_r16_a1_and_late_ready_rows_hold_through_the_pump(self) -> None:
        # test_r16_a1_... and test_r16_b1_sibling_a_late_ready_... with the pump: lines received past their interval are still candidates (A1: no typed line), and a READY
        # received past the start bound is still the start refusal
        child = (self.AT + self.BURST + '$r0 = At 0.5; Till (At 3.8); Burst @("$r0 READY", "$r0 FILE packageZip z.zip", "$($r0 + 1) LINE MISSING:packageZip:z.zip"); '
                 "Till (At 6.5); Say HALT ('late ' + $r0 + ' ' + (At 3.8)); [Threading.Thread]::Sleep(20000)")
        out = self.direct(child, 1.5, "30", 30, item="packageZip z.zip", seams=self.PUMP_SEAM + "$script:VenueTestPreWaitDelayMs = 1500; $script:VenueTestWaiterJudgeDelayMs = 2500",
                          tail=self.STALL_TAIL + self.PUMP_TAIL)
        self.assertIn("STALLED=True ON=[packageZip z.zip] PARTIAL=[] ERR=", out, out)
        self.assertIn("PUMPED=True", out, out)
        child = (self.AT + "$r0 = At 0.5; $d = At 2.5; Till $d; Say READY '' $r0; Till (At 5.0); Say HALT ('late ' + [long]$req.startTs + ' ' + $d); [Threading.Thread]::Sleep(20000)")
        out = self.direct(child, 1, "30", 30, seams=self.PUMP_SEAM + "$script:VenueArtifactChildStartSec = 1.0; $script:VenueTestPreWaitDelayMs = 3000", tail=self.STALL_TAIL + self.PUMP_TAIL)
        self.assertIn("STALLED=False ON=[] PARTIAL=[] ERR=the hash child did not start in 2 s (no READY line)", out, out)
        self.assertIn("PUMPED=True", out, out)

    # ---- r17b (adversary-0d01f992.json A1, A7 on 0d01f992): finishing r17 ----

    # A1/A7's row: READY and FILE stamped t0 = 2 s (the FILE's interval ends at 3.5 s, stall 1.5 s), the MISSING written at {m} s and stamped {stamp} (empty: the
    # write's own tick), then 'HALT late t0 d' written at d = {d} s
    R17B_HALT_ROW = ('$t0 = At 2.0; Till $t0; Burst @("$t0 READY", "$t0 FILE packageZip z.zip"); Till (At {m}); Say LINE MISSING:packageZip:z.zip {stamp}; '
                     "$d = At {d}; Till $d; Say HALT ('late ' + $t0 + ' ' + $d); [Threading.Thread]::Sleep(20000)")

    def test_r17b_a1_a7_timing_sweep_the_halt_rollback_cuts_by_the_receipt_tick(self) -> None:
        # TIMING_SWEEP (adversary-0d01f992.json A1 and A7, read through the pump), the MISSING's delivery swept across the FILE interval's end at 3.5 s against the waiter's
        # resume W = 3.0, 4.4, 5.5 s:
        # - A1, timely: the MISSING written (and stamped) at M = 2.011 or 3.3 s, then a FALSE 'HALT late t0 3.6' (the child's post-write stamp taken after a pause): the
        #   pump received the MISSING inside its interval, so it stays evidence: the ZIP stall WITH the MISSING. RED on 0d01f992: the rollback cut every line stamped
        #   after t0, so the MISSING was dropped.
        # - A7, late: the MISSING stamped t0 (equal to the interval's start) but written at M = 3.6 or 3.8 s, its true HALT written at once: the pump received it past
        #   its interval, so it never survives: the ZIP stall with no typed line. RED on 0d01f992 wherever the HALT is read (W 4.4/5.5): a stamp equal to t0 was kept.
        cases: list[tuple[str, str, float, int, str]] = []
        for w in (3000, 4400, 5500):
            cases += [("timely", self.R17B_HALT_ROW.format(m=m, stamp="", d="3.6"), 1.5, w, m) for m in ("2.011", "3.3")]
            cases += [("late", self.R17B_HALT_ROW.format(m=m, stamp="$t0", d=m), 1.5, w, m) for m in ("3.6", "3.8")]
        rows = self.r16_sweep(cases, pump=True)
        want = {"timely": "STALLED=True ON=[packageZip z.zip] PARTIAL=[MISSING:packageZip:z.zip]", "late": "STALLED=True ON=[packageZip z.zip] PARTIAL=[]"}
        self.assertEqual(self.r16_judge(rows, want), [], rows)
        self.assert_every_row_pumped(len(cases))

    # adversary-e5edd523.json A3's row, scaled (stall 1.5 s): every line stamped in time (ZIP FILE 2.0 s, MISSING 2.01, exe FILE 2.2 and lookup 2.21, DLL FILE 2.5 and
    # lookup 2.51), all but READY/FILE RECEIVED together at {b} s; the DLL open, stamped 2.52, delivered at 4.2 s (past the lookup's interval end at 4.01 s), its HALT at 4.3
    R17B_EARLIER_LATE = ('$t0 = At 2.0; Till $t0; Burst @("$t0 READY", "$t0 FILE packageZip z.zip"); Till (At {b}); '
                         'Burst @("$(At 2.01) LINE MISSING:packageZip:z.zip", "$(At 2.2) FILE exe e.exe", "$(At 2.21) STEP lookup", "$(At 2.5) FILE dll d.dll", "$(At 2.51) STEP lookup"); '
                         "Till (At 4.2); Say STEP open (At 2.52); Till (At 4.3); Say HALT ('late ' + (At 2.51) + ' ' + (At 4.2)); [Threading.Thread]::Sleep(20000)")

    def test_r17b_e5edd523_a3_timing_sweep_a_later_rollback_keeps_an_earlier_confirmed_line(self) -> None:
        # TIMING_SWEEP (adversary-e5edd523.json A3, read through the pump): the burst received at B = 2.6 s (every line in time), 3.6 or 3.9 s (the MISSING received
        # past its interval's end at 3.5 s, then CONFIRMED by the exe and DLL lines after it) against the waiter's resume W = 4.4, 5.5 s. The HALT names the DLL lookup's
        # interval, so only the lines stamped at or after it are judged by their receipt: the DLL stall WITH the MISSING at every point. RED on e5edd523 at B 3.6/3.9:
        # the rollback cut at the first line received late anywhere, the MISSING, so it named the ZIP with no typed line.
        cases = [("earlier", self.R17B_EARLIER_LATE.format(b=b), 1.5, w, b) for w in (4400, 5500) for b in ("2.6", "3.6", "3.9")]
        rows = self.r16_sweep(cases, pump=True)
        self.assertEqual(self.r16_judge(rows, {"earlier": "STALLED=True ON=[dll d.dll] PARTIAL=[MISSING:packageZip:z.zip]"}), [], rows)
        self.assert_every_row_pumped(len(cases))

    # ---- r21 (sol r20 B1 and B2 on 144659c0) ----

    def rollback_keep(self, cases: list[tuple[str, int, int, int, bool, list[tuple[int, str, str, int | None, int]]]]) -> dict[str, int]:
        # Get-VenueRollbackKeep (the rollback's one cut, integers only) for each case: (name, Ts, launch tick, READY's stamp, READY received late, the accepted lines
        # [stamp, kind, payload, received tick or None (no pump), the instant of the interval the line closed]); {name: lines kept}
        def line(h: tuple[int, str, str, int | None, int]) -> str:
            return f"[object[]]@([long]{h[0]}, {q(h[1])}, {q(h[2])}, {'$null' if h[3] is None else f'[long]{h[3]}'}, [long]{h[4]})"
        body = ["$out = [Collections.Generic.List[string]]::new()"]
        for name, ts, launch, ready, rcv_late, hist in cases:
            body.append("$h = [Collections.Generic.List[object]]::new(); " + "".join(f"$h.Add({line(x)}); " for x in hist)
                        + f"$out.Add('RKEEP {name} ' + (& (Get-Module VenueChain) {{ param($hh) Get-VenueRollbackKeep -Hist $hh -Ts {ts} -LaunchTs {launch} -ReadyTs {ready} "
                        + f"-ReadyRcvLate ${str(rcv_late).lower()} }} $h))")
        body.append("$out -join [Environment]::NewLine")
        # hundreds of cases: the script goes in a file (-File), never on the command line (its length limit)
        script = self.case / f"rollback-keep-{len(cases)}.ps1"
        script.write_text(f"Import-Module {q(MODULE)} -Force -DisableNameChecking\n" + "\n".join(body) + "\n", encoding="utf-8")
        p = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script)], capture_output=True, text=True, timeout=300, stdin=subprocess.DEVNULL)
        out = p.stdout + p.stderr
        got = {m.group(1): int(m.group(2)) for m in re.finditer(r"^RKEEP (\S+) (\d+)\s*$", out, re.M)}
        self.assertEqual(len(got), len(cases), out)
        return got

    # sol r20 B1's catalogue row in ms ticks (launch 0, stall 1500): READY 1.900 s, the ZIP's FILE 2.000 s (its interval ends 3.400 s), the anchor stamped 3.490 s (its
    # interval ends 3.500 s) and RECEIVED at R, the next line stamped 3.510 s (its interval ends 4.990 s) received at N, then 'HALT late 3490 5200': Ts = 3490.
    # The anchor kinds (sol: "The MISMATCH, FILE and READ rows share this cutoff"), each with the timely lines the real child writes before it.
    R21_KINDS = {
        "missing": ([], ("LINE", "MISSING:packageZip:z.zip"), ("FILE", "exe e.exe")),
        "mismatch": ([("STEP", "lookup"), ("STEP", "open"), ("READ", "4099"), ("READ", "0")], ("LINE", "MISMATCH:packageZip:z.zip:00"), ("FILE", "exe e.exe")),
        "file": ([("LINE", "MISSING:packageZip:z.zip")], ("FILE", "dll d.dll"), ("STEP", "lookup")),
        "read": ([("STEP", "lookup"), ("STEP", "open")], ("READ", "4099"), ("READ", "0")),
    }

    def r21_b1_hist(self, kind: str, r: int, n: int) -> list[tuple[int, str, str, int | None, int]]:
        pre, anchor, nxt = self.R21_KINDS[kind]
        hist: list[tuple[int, str, str, int | None, int]] = [(2000, "FILE", "packageZip z.zip", 2000, 3400)]
        for pk, pp in pre:
            hist.append((2000, pk, pp, 2000, 3500))
        hist.append((3490, anchor[0], anchor[1], r, hist[-1][0] + 1500))
        hist.append((3510, nxt[0], nxt[1], n, 3490 + 1500))
        return hist

    def test_r21_b1_timing_sweep_the_halts_own_anchor_is_kept_whatever_its_receipt(self) -> None:
        # TIMING_SWEEP (sol r20 B1, deterministic: integer ticks, no clock): the anchor's receipt R swept across its interval's end (3.500 s) from 3.480 to 3.520 s in
        # 1 ms steps, the next line's receipt N = 4.980, 4.990, 4.991 and 5.200 s against ITS end (4.990 s), for each anchor kind. The child names the anchor's stamp in
        # 'HALT late 3490 5200' only because its own post-write stamp found the anchor delivered in time (its late record is set at the FIRST late delivery, and a later
        # line follows only a timely one), and either stamp bounds the delivery, so the anchor stays evidence at every R. The line after it is judged by its receipt
        # (r17b A1/A7): kept at N <= 4.990, cut past it. RED on 144659c0 at every R > 3.500 (sol's replay: kept on r16, dropped on r20).
        cases = []
        for kind in self.R21_KINDS:
            for r in range(3480, 3521):
                for n in (4980, 4990, 4991, 5200):
                    cases.append((f"{kind}-{r}-{n}", 3490, 0, 1900, False, self.r21_b1_hist(kind, r, n)))
        got = self.rollback_keep(cases)
        bad = []
        for kind, (pre, _a, _n) in self.R21_KINDS.items():
            for r in range(3480, 3521):
                for n in (4980, 4990, 4991, 5200):
                    want = 1 + len(pre) + 1 + (1 if n <= 4990 else 0)
                    if got[f"{kind}-{r}-{n}"] != want:
                        bad.append((kind, r, n, got[f"{kind}-{r}-{n}"], want))
        self.assertEqual(bad, [])

    def test_r21_b1_the_anchor_rule_holds_only_where_the_anchor_is_one_line(self) -> None:
        # the contrasts the anchor rule must not move (GREEN before and after r21):
        # - r17b A7: READY, the FILE and the MISSING all stamped t0 = 2.000 s, the MISSING received at 3.600 s (past 3.500 s), 'HALT late t0 3600': the anchor may be
        #   READY, the FILE or the MISSING, so no line is exempt and the late MISSING is cut (keep 1); the same with READY at 1.900 s (two lines stamped t0): keep 1;
        # - e5edd523 A3: a line stamped BEFORE Ts and received late stays, and the line after the anchor received past its interval is cut (keep 4);
        # - a late READY's start rollback keeps nothing; without the pump (no receipt) the lines stamped at or before Ts stay.
        a7 = [(2000, "FILE", "packageZip z.zip", 2000, 3500), (2000, "LINE", "MISSING:packageZip:z.zip", 3600, 3500)]
        a7b = [(2000, "FILE", "packageZip z.zip", 2000, 3400), (2000, "LINE", "MISSING:packageZip:z.zip", 3600, 3500)]
        a3 = [(2000, "FILE", "packageZip z.zip", 2000, 3500), (2010, "LINE", "MISSING:packageZip:z.zip", 3900, 3500), (2500, "FILE", "dll d.dll", 3900, 3510),
              (2510, "STEP", "lookup", 3900, 4000), (2520, "STEP", "open", 4200, 4010)]
        nopump = [(2000, "FILE", "packageZip z.zip", None, 3500), (3490, "LINE", "MISSING:packageZip:z.zip", None, 3500), (3510, "FILE", "exe e.exe", None, 4990)]
        got = self.rollback_keep([("a7", 2000, 0, 2000, False, a7), ("a7b", 2000, 0, 1900, False, a7b), ("a3", 2510, 0, 1900, False, a3),
                                  ("startlate", 0, 0, 500, True, a3), ("nopump", 3490, 0, 1900, False, nopump)])
        self.assertEqual(got, {"a7": 1, "a7b": 1, "a3": 4, "startlate": 0, "nopump": 2})

    # sol r20 B1's row through the REAL waiter and the pump, scaled (stall 1.5 s, end 30 s; times from the launch): READY and the ZIP's FILE stamped t0 = 2 s with the
    # timely lines before the anchor; the anchor stamped 3.3 s and written at 3.8 s (received past its interval's end at about 3.5 s: the pump receipt that lags the
    # child's flush), the next line stamped 3.4 s and written at 5.2 s (past the anchor's interval end at 4.8 s), and 'HALT late 3.3 5.2' written at {h} s.
    R21_ANCHOR_ROW = ('$t0 = At 2.0; Till $t0; Burst (@("$t0 READY", "$t0 FILE packageZip z.zip") + @({pre})); Till (At 3.8); Say {ak} {ap} (At 3.3); Till (At 5.2); '
                      "Say {nk} {np} (At 3.4); Till (At {h}); Say HALT ('late ' + (At 3.3) + ' ' + (At 5.2)); [Threading.Thread]::Sleep(20000)")

    def r21_sweep(self, cases: list[tuple[str, str, float, int, float, int, int]]) -> list[tuple[str, ...]]:
        # each case (row, child body, stall S, waiter resume W ms, end E s, pre-stop delay ms, per-record cost ms), read through the pump
        rows_ps = ", ".join(f"@('{row}', {q(self.fake(self.AT + self.BURST + body))}, {s}, {w}, {e}, {p}, {c})" for row, body, s, w, e, p, c in cases)
        body = (
            self.PUMP_WAIT
            + "$items = @(@{ label = 'packageZip'; name = 'z.zip'; path = 'unused'; sha = 'unused' })\n"
            f"foreach ($case in @({rows_ps})) {{\n"
            "  & (Get-Module VenueChain) { param($f, $w, $p, $c) $script:VenueTestArtifactHashChildPath = $f; $script:VenueTestPreWaitDelayMs = $w; $script:VenueTestPreStopDelayMs = $p\n"
            "    $script:VenueTestPerRecordDelayMs = $c; $script:VenueTestKillLogOn = $true; $script:VenueTestKillLog = $null } $case[1] $case[3] $case[5] $case[6]\n"
            "  $clock = [Diagnostics.Stopwatch]::StartNew()\n"
            "  $r = & (Get-Module VenueChain) { param($cl, $i, $s, $e) Invoke-VenueArtifactHashChild -Items $i -Clock $cl -EndSec $e -StallSec $s -TimeoutSec 30 } $clock $items $case[2] $case[4]\n"
            "  'R21SWEEP ' + $case[0] + ' ' + $case[3] + ' ' + $case[6] + ' ' + " + self.KILL_AT + " + ' STALLED=' + [bool]$r.stalled + ' ON=[' + $r.stalledOn + '] PARTIAL=[' + "
            "(@($r.partial) -join ',') + '] PUMPED=' + (& (Get-Module VenueChain) { [bool]$script:VenueTestLastReadPumped }) + ' ERR=' + $r.error\n"
            "}\n"
            "& (Get-Module VenueChain) { $script:VenueTestPreWaitDelayMs = 0; $script:VenueTestPerRecordDelayMs = 0; $script:VenueTestKillLogOn = $false }")
        out = self.run_ps(body)
        rows = re.findall(r"^R21SWEEP (\S+) (\d+) (\d+) " + self.KILL_RE + r" (STALLED=\w+ ON=\[[^\]]*\] PARTIAL=\[[^\]]*\]) PUMPED=(\w+) ERR=(.*)$", out, re.M)
        self.assertEqual(len(rows), len(cases), out)
        return rows

    def test_r21_b1_sol_row_a_timely_anchor_received_late_survives_every_rollback_path(self) -> None:
        # sol r20 B1 (expect BUILD_ARTIFACT_MISSING), each anchor kind through each path that rolls back to the anchor's interval:
        # - main: the waiter resumes at 5.8 s, after the HALT (5.3 s): the drain reads the HALT ($haltOf -> $rollTo);
        # - trail: it resumes at 5.5 s, decides the stall on its own read (the next line's interval ended at 4.9 s), and its kill is held 1 s (VenueTestPreStopDelayMs) so
        #   the HALT (5.7 s) is in the pipe when the trailing read takes it ($haltOf -> $rollTo);
        # - unconf: the same decision with the HALT due at 7.5 s, after the kill: the next line is the unconfirmed candidate and the rollback is to its interval.
        # The anchor stays at every point: ZIP MISSING / MISMATCH, the DLL's FILE (the stall names the DLL), the READ (4099 bytes). RED on 144659c0 everywhere.
        pre = {"missing": "", "mismatch": '"$($t0 + 1) STEP lookup", "$($t0 + 2) STEP open", "$($t0 + 3) READ 4099", "$($t0 + 4) READ 0"',
               "file": '"$($t0 + 1) LINE MISSING:packageZip:z.zip"', "read": '"$($t0 + 1) STEP lookup", "$($t0 + 2) STEP open"'}
        ps = {"missing": ("LINE MISSING:packageZip:z.zip", "FILE 'exe e.exe'"), "mismatch": ("LINE MISMATCH:packageZip:z.zip:00", "FILE 'exe e.exe'"),
              "file": ("FILE 'dll d.dll'", "STEP lookup"), "read": ("READ 4099", "READ 0")}
        paths = {"main": (5800, "5.3", 0), "trail": (5500, "5.7", 1000), "unconf": (5500, "7.5", 0)}
        cases = []
        for kind in pre:
            ak, ap = ps[kind][0].split(" ", 1)
            nk, np_ = ps[kind][1].split(" ", 1)
            for path, (w, h, stop) in paths.items():
                cases.append((f"{kind}-{path}", self.R21_ANCHOR_ROW.format(pre=pre[kind], ak=ak, ap=ap, nk=nk, np=np_, h=h), 1.5, w, 30, stop, 0))
        rows = self.r21_sweep(cases)
        want = {"missing": "STALLED=True ON=[packageZip z.zip] PARTIAL=[MISSING:packageZip:z.zip]",
                "mismatch": "STALLED=True ON=[packageZip z.zip] PARTIAL=[MISMATCH:packageZip:z.zip:00]",
                "file": "STALLED=True ON=[dll d.dll] PARTIAL=[MISSING:packageZip:z.zip]", "read": "STALLED=True ON=[packageZip z.zip] PARTIAL=[]"}
        bad = []
        for row, _w, _c, _k, _s, _e, got, pumped, err in rows:
            kind = row.split("-")[0]
            if got != want[kind] or pumped != "True" or (kind == "read" and "after 4099 bytes" not in err):
                bad.append((row, got, pumped, err))
        self.assertEqual(bad, [], rows)

    def test_r21_b2_timing_sweep_a_pump_backlog_never_holds_termination_past_the_end(self) -> None:
        # TIMING_SWEEP (sol r20 B2, the waiter's cost per queued record a seam, VenueTestPerRecordDelayMs): READY, the ZIP's FILE and n timely 'READ 1048576' lines
        # stamped and received at 1.0 s, then the child's next read blocks; stall 30 s (no interval expires), end E = 3.0 s. The waiter resumes at W = 2.8 s (before the
        # end) or 3.1 s (after it) and spends C = 5 or 20 ms per record; n = 50, 100, 200 (a scaling ratio: n, 2n, 4n). The fixed end interrupts the drain at the first
        # record boundary one wait grant (50 ms) past max(E, W), so termination is requested within that grant and one record (plus 0.25 s of host slack) of max(E, W)
        # at every point, and the lateness does not grow with n (n = 200 within 0.2 s of n = 50). RED on 144659c0: the drain ran every queued record first (about
        # W + n * C).
        cases = []
        for n in (50, 100, 200):
            body = ('$a = At 1.0; Till $a; Burst (@("$a READY", "$a FILE packageZip z.zip") + @(for ($k = 0; $k -lt ' + str(n) + '; $k++) { "$a READ 1048576" })); '
                    "[Threading.Thread]::Sleep(30000)")
            for w in (2800, 3100):
                for c in (5, 20):
                    cases.append((f"n{n}", body, 30, w, 3.0, 0, c))
        rows = self.r21_sweep(cases)
        late: dict[tuple[str, str, str], float] = {}
        bad = []
        for row, w, c, kill_at, _s, end_at, _got, pumped, err in rows:
            lateness = float(kill_at) - max(float(end_at), int(w) / 1000.0)
            late[(row, w, c)] = lateness
            if lateness > int(c) / 1000.0 + 0.05 + 0.25 or pumped != "True":
                bad.append(("termination past max(end, resume) by more than one grant and one record", row, w, c, round(lateness, 3), pumped, err))
        for w in ("2800", "3100"):
            for c in ("5", "20"):
                if late[("n200", w, c)] - late[("n50", w, c)] > 0.2:
                    bad.append(("lateness grows with the backlog", w, c, round(late[("n50", w, c)], 3), round(late[("n200", w, c)], 3)))
        self.assertEqual(bad, [], rows)

    # ---- r24 (sol r23 B2 on d99b3c73) ----

    # A stand-in for the module's line pump (same name, loaded first, so the module's own compile skips it) that hands the waiter its records INTERMITTENTLY: one record in
    # Every is not completed yet at the waiter's look right after it asked for it, and is completed at the next look (the next drain's). That is sol's schedule without a race:
    # with Every = 1 each drain takes exactly one record. The pump makes the records itself (READY, the ZIP's FILE, Reads timely READs, all stamped and received at the
    # launch) and holds the waiter until the tick ResumeAt (the waiter builds its pump on its own thread, right before its loop), so neither the child's start nor the host's
    # load moves the schedule. LateStart: the launch itself ran past ResumeAt, so the point was not that schedule. Takes: the tick at which each record was taken (the waiter
    # asks for the next one right after taking one). Looks: the not-yet looks.
    R24_PUMP = r"""
using System;
public sealed class R24LookTask : System.Threading.Tasks.Task<object[]> {
    int left;
    public R24LookTask(object[] got, int notYet) : base(() => got) { left = notYet; RunSynchronously(); }
    public new bool IsCompleted { get { if (left > 0) { left--; MlvVenueLinePump.Looks++; return false; } return true; } }
}
public sealed class MlvVenueLinePump {
    public static int Every = 1; public static int Reads = 0; public static long ResumeAt = 0; public static int Looks = 0; public static bool LateStart = false;
    public static System.Collections.Generic.List<long> Takes = new System.Collections.Generic.List<long>();
    int asked = 0; readonly long at;
    public MlvVenueLinePump(System.IO.TextReader reader) {
        at = System.Diagnostics.Stopwatch.GetTimestamp(); Looks = 0; Takes.Clear(); LateStart = at >= ResumeAt;
        while (System.Diagnostics.Stopwatch.GetTimestamp() < ResumeAt) { System.Threading.Thread.Sleep(1); }
    }
    public System.Threading.Tasks.Task<object[]> NextAsync() {
        if (asked > 0) { Takes.Add(System.Diagnostics.Stopwatch.GetTimestamp()); }
        int k = asked++;
        if (k >= Reads + 2) { return new System.Threading.Tasks.TaskCompletionSource<object[]>().Task; }
        string text = at + (k == 0 ? " READY" : (k == 1 ? " FILE packageZip z.zip" : " READ 1048576"));
        return new R24LookTask(new object[] { text, at }, (k > 0 && k % Every == 0) ? 1 : 0);
    }
}
"""

    def test_r24_b2_timing_sweep_the_post_end_grant_is_never_renewed_by_progress(self) -> None:
        # TIMING_SWEEP (sol r23 B2): n timely READs (after READY and the ZIP's FILE), stall 30 s, end E = 2.0 s, handed over K per drain (K = 1: exactly one, sol's trace;
        # K = 3: a drain that also reads the counter between records). The waiter resumes at E + W, W swept across the end from -200 to 400 ms, and spends C ms per record;
        # n = 50, 100, 200. The grant after the end is opened ONCE, by the first read that finds the end passed (at most one record after max(E, resume)), so at every
        # point, whatever n is:
        # - at most floor(50 / C) + 2 records are taken after the end (each costs C ms of the one 50 ms grant: a count, so a slow host cannot fail it);
        # - termination is requested within that grant and two records (plus 0.25 s of host slack) of max(E, resume).
        # RED on d99b3c73: every drain that moved skipped the expiry check and the next one opened a new grant (about resume + n * C: 1, 2 and 4 s late at W = 100, C = 20).
        points = [(n, w, c, 1) for n in (50, 100, 200) for w, c in ((-200, 20), (100, 20), (100, 5))]
        points += [(100, w, 20, 1) for w in (-50, 0, 50, 400)] + [(n, 100, 5, 3) for n in (50, 200)] + [(200, -50, 5, 3)]
        body = (
            "Add-Type -ErrorAction Stop -TypeDefinition @'" + self.R24_PUMP + "'@\n" + self.PUMP_WAIT
            + "$items = @(@{ label = 'packageZip'; name = 'z.zip'; path = 'unused'; sha = 'unused' }); $f = [double][Diagnostics.Stopwatch]::Frequency\n"
            f"& (Get-Module VenueChain) {{ $script:VenueTestArtifactHashChildPath = {q(self.fake('[Threading.Thread]::Sleep(60000)'))}; $script:VenueTestKillLogOn = $true }}\n"
            "foreach ($p in @(" + ", ".join(f"@({n}, {w}, {c}, {k})" for n, w, c, k in points) + ")) {\n"
            # a launch that took longer than the resume tick is not the point's schedule: it is run again, at most 5 times (LATESTART when every try was)
            "  for ($try = 1; $try -le 5; $try++) {\n"
            "    & (Get-Module VenueChain) { param($c) $script:VenueTestPerRecordDelayMs = $c; $script:VenueTestKillLog = $null } $p[2]\n"
            "    [MlvVenueLinePump]::Reads = $p[0]; [MlvVenueLinePump]::Every = $p[3]; [MlvVenueLinePump]::LateStart = $true\n"
            "    $clock = [Diagnostics.Stopwatch]::StartNew(); [MlvVenueLinePump]::ResumeAt = [Diagnostics.Stopwatch]::GetTimestamp() + [long]((2.0 + $p[1] / 1000.0) * $f)\n"
            "    $r = & (Get-Module VenueChain) { param($cl, $i) Invoke-VenueArtifactHashChild -Items $i -Clock $cl -EndSec 2.0 -StallSec 30 -TimeoutSec 30 } $clock $items\n"
            "    if (-not [MlvVenueLinePump]::LateStart) { break }\n"
            "  }\n"
            "  $kl = & (Get-Module VenueChain) { $script:VenueTestKillLog }; $takes = [MlvVenueLinePump]::Takes; $from = [Math]::Max([long]$kl[4], [MlvVenueLinePump]::ResumeAt)\n"
            "  'R24SWEEP ' + ($p -join ' ') + ' LATE=' + (([double]$kl[0] - [double]$from) / $f).ToString('0.000', " + SEC + ") + ' AFTER=' + @($takes | Where-Object { $_ -gt $kl[4] }).Count"
            " + ' LOOKS=' + [MlvVenueLinePump]::Looks + ' ' + $(if ([MlvVenueLinePump]::LateStart) { 'LATESTART' } else { 'ONTIME' })"
            " + ' PUMPED=' + (& (Get-Module VenueChain) { [bool]$script:VenueTestLastReadPumped }) + ' STALLED=' + [bool]$r.stalled + ' ANSWERED=' + [bool]$r.answered + ' ERR=' + $r.error\n"
            "}")
        out = self.run_ps(body)
        rows = re.findall(r"^R24SWEEP (\d+) (-?\d+) (\d+) (\d+) LATE=(-?[0-9.]+) AFTER=(\d+) LOOKS=(\d+) (\w+) PUMPED=(\w+) STALLED=(\w+) ANSWERED=(\w+) ERR=(.*)$", out, re.M)
        self.assertEqual(len(rows), len(points), out)
        # one line per point in the run's own output: (n, W, C, K), lateness s, records taken after the end
        print("R24POINTS " + "; ".join(f"({r[0]}, {r[1]}, {r[2]}, {r[3]}) late={r[4]} after={r[5]}" for r in rows))
        bad = []
        for n, w, c, k, late, after, looks, start, pumped, stalled, answered, err in rows:
            key = (int(n), int(w), int(c), int(k))
            # the row is sol's input only when the records really came one drain at a time, through this pump, from an on-time start; and it is the end's refusal
            if int(looks) < 1 or (start, pumped, stalled, answered) != ("ONTIME", "True", "False", "False") or not err.startswith("no answer in "):
                bad.append(("not the intermittent row, or not the end's refusal", key, looks, start, pumped, stalled, answered, err))
            if int(after) > 50 // int(c) + 2:
                bad.append(("more records taken after the end than one grant holds", key, int(after)))
            if float(late) > 0.05 + 2 * int(c) / 1000.0 + 0.25:
                bad.append(("termination past max(end, resume) by more than one grant and two records", key, float(late)))
        self.assertEqual(bad, [])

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
        # r12 (sol r11 B4): with the guard's own least room (-ArtifactMinSec $script:GuardReadMinSec)
        # r14 (CI run 47605847974): the floor goes BEFORE the stall and the bounds, so the call still ends with the preflight's own 30 s + 300 s bounds that
        # test_venue_lease_batch.py pins as the 330.0 cap's terms (`-TimeoutSec 30 -VerifyArtifacts -ArtifactTimeoutSec 300 }`)
        self.assertIn("-ArtifactMinSec $script:GuardReadMinSec -ArtifactStallSec 60 -TimeoutSec 30 -VerifyArtifacts -ArtifactTimeoutSec 300 }", text)
        # and on the CALL line itself (a comment quoting the spelling never satisfies it): the floor, the stall and the bounds, with the bounds last
        call = re.search(r"^[ \t]*if \(-not \$builds\.Contains\(\$it\.sourceCommit\)\) \{ \$builds\[\$it\.sourceCommit\] = Get-VenueStagedBuildManifest [^\n]*$", text, re.MULTILINE)
        self.assertIsNotNone(call, "the preflight's staged-build call line")
        self.assertTrue(call.group(0).rstrip().endswith("-ArtifactMinSec $script:GuardReadMinSec -ArtifactStallSec 60 -TimeoutSec 30 -VerifyArtifacts -ArtifactTimeoutSec 300 }"), call.group(0))
        # the token and exit stay SHARE_UNREACHABLE; the file is an added field
        self.assertRegex(text, r"Stop-PlanRefused 'SHARE_UNREACHABLE' \$it\.item \"[^\n]*\$\(\$st\.error\)\$\(if \(\$st\.artifactStall\) \{ ' stalled=' \+")

    def test_r3_p6_a2_a_typed_artifact_refusal_names_the_stalled_file_too(self) -> None:
        # adversary-739331e3.json A2 sibling Invoke-VenueLeaseBatch.ps1:1783: the typed BUILD_ARTIFACT_* refusal carries stalled=<label>:<name> when the hash also stalled.
        text = RUNNER.read_text(encoding="utf-8")
        self.assertRegex(text, r"Stop-PlanRefused \$ap\[0\] \$it\.item \"[^\n]*\$\(\$ap\[1\]\)\$\(if \(\$st\.artifactStall\) \{ ' stalled=' \+")

    def test_r8_the_child_is_started_with_explicit_arguments_and_killed_with_its_tree(self) -> None:
        # the hub ruling's shape, pinned: absolute pwsh and child paths through ProcessStartInfo.ArgumentList (no shell string), a hidden window, and Kill(entireProcessTree)
        # in the waiter's finally; the r7 shared-snapshot protocol is gone from the module
        text = MODULE.read_text(encoding="utf-8")
        start = text.index("function Invoke-VenueArtifactHashChild {")
        body = text[start:text.index("\nfunction ", start + 10)]
        self.assertIn("$psi.ArgumentList.Add(", body)
        self.assertIn("Join-Path $PSScriptRoot 'VenueArtifactHashChild.ps1'", body)
        self.assertIn("$psi.UseShellExecute = $false; $psi.CreateNoWindow = $true", body)
        # r8 fix 1 (adversary-3652b5a4.json A1/A6): the tree kill is unconditional, confirmed, and repeated in finally; r9 (A3/A4): the request is in the child's environment
        self.assertIn("$psi.Environment['MLV_VENUE_HASH_REQ_PARTS'] = [string]$reqParts", body)
        self.assertNotIn("-RequestPath", body)
        self.assertIn("try { $proc.Kill($true) } catch { $err = $true }", body)
        self.assertIn("Start-DvGitInJob -Native $n -Job $j -Psi $s -BeforeResume $b", body)
        self.assertRegex(body, r"\} finally \{\s*(?:#[^\n]*\n\s*)*\[void\]\(& \$kill\)")
        for gone in ("New-VenueHashProgress", "New-VenueHashSnapshot", "Publish-VenueHashSnapshot", "VenueHashProgressOps", "Interlocked", "-Progress $progress"):
            self.assertNotIn(gone, text, gone)
        self.assertTrue(CHILD.is_file(), CHILD)


if __name__ == "__main__":
    unittest.main()
