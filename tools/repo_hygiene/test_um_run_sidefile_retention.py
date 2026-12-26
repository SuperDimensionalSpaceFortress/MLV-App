"""ULTRA-MAGNUS-G-SOURCE-ZIP-RETENTION-1: um-run.ps1 bounds the <stem>-source.zip side files it leaves in an agent inbox.

Neither agent ever removes a side file (they move only the job, its meta.json and its cancel file to processed\\), so every
DLL-pair submission left its ~0.31 GB source zip in Ultra-Magnus inbox\\ for good: 560 zips, 175.9 GB, G: 7.3 MB free on
2026-12-22. These tests pin the retention (tools/profiling/UmRunSideFileRetention.psm1) against synthetic shares:

  1. keep-newest-N per subject, inside inbox\\ only, source zips only;
  2. a zip the current invocation, a live job (inbox job/claim/in-flight part, running\\) or a lease (slot-holders\\,
     notafter\\) names survives;
  3. fail closed: a job or lease read that fails deletes nothing;
  4. -DryRun deletes nothing;
  5. end to end, um-run.ps1 with a side file runs the retention before its drop (RED on fork/master 764a1ff0).
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
UM_RUN = ROOT / "tools" / "profiling" / "um-run.ps1"
RETENTION = ROOT / "tools" / "profiling" / "UmRunSideFileRetention.psm1"
PWSH = shutil.which("pwsh")

DLL = "playback-attr-3-cuda-dllpair"


def _q(path: Path | str) -> str:
    return "'" + str(path).replace("'", "''") + "'"


def _sha(i: int) -> str:
    return f"{i:012x}"


@unittest.skipIf(PWSH is None, "pwsh is not on PATH")
@unittest.skipUnless(os.name == "nt", "the agent shares are Windows paths")
class _Share(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="umret-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(os.path.realpath(self._tmp.name))
        self.share = self.tmp / "agent"
        self.inbox = self.share / "inbox"
        self.running = self.share / "running"
        self.processed = self.share / "processed"
        for d in (self.inbox, self.running, self.processed, self.share / "outbox"):
            d.mkdir(parents=True)
        (self.share / "heartbeat.txt").write_text("alive", encoding="utf-8")

    def zip(self, name: str, age_hours: float, folder: Path | None = None, size: int = 1024) -> Path:
        p = (folder or self.inbox) / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(b"z" * size)
        stamp = time.time() - age_hours * 3600
        os.utime(p, (stamp, stamp))
        return p

    def dll_zips(self, count: int) -> list[Path]:
        """`count` DLL-pair zips, OLDEST first (index 0 is the oldest)."""
        return [self.zip(f"{DLL}-{_sha(i)}-source.zip", age_hours=10 * (count - i)) for i in range(count)]

    def pwsh(self, body: str) -> subprocess.CompletedProcess:
        script = self.tmp / f"case-{time.monotonic_ns()}.ps1"
        script.write_text("$ErrorActionPreference = 'Stop'\n"
                          f"Import-Module {_q(RETENTION)} -Force\n" + body, encoding="utf-8")
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(script)],
                              capture_output=True, text=True, timeout=180)
        self.assertEqual(proc.returncode, 0, f"{proc.stdout}\n{proc.stderr}")
        return proc

    def retain(self, extra: str = "", prelude: str = "") -> dict:
        proc = self.pwsh(prelude +
                         f"$r = Invoke-UmRunSideFileRetention -AgentShare {_q(self.share)} {extra}\n"
                         "Write-Output ('JSON=' + ($r | ConvertTo-Json -Depth 5 -Compress))\n")
        line = next(l for l in proc.stdout.splitlines() if l.startswith("JSON="))
        return json.loads(line[len("JSON="):])

    def names(self, folder: Path | None = None) -> set[str]:
        return {p.name for p in (folder or self.inbox).iterdir()}


class SubjectTests(_Share):
    def test_subject_strips_the_sha_token_and_its_suffix(self) -> None:
        proc = self.pwsh(
            "foreach ($n in @('playback-attr-3-cuda-dllpair-4b20b66f7401-source.zip',"
            " 'playback-attr-3-cuda-dllpair-8c6e586b8609-pf2r1218-source.zip',"
            " 'c2-submit-2-6c6b65b1-um-compile-source.zip', 'demo-source.zip', 'demo.zip', 'x-source.zip.tmp')) {"
            " Write-Output (\"S=$n=\" + [string](Get-UmRunSideFileSubject -Name $n)) }\n")
        got = dict(l[2:].rsplit("=", 1) for l in proc.stdout.splitlines() if l.startswith("S="))
        self.assertEqual(got["playback-attr-3-cuda-dllpair-4b20b66f7401-source.zip"], DLL)
        self.assertEqual(got["playback-attr-3-cuda-dllpair-8c6e586b8609-pf2r1218-source.zip"], DLL)
        self.assertEqual(got["c2-submit-2-6c6b65b1-um-compile-source.zip"], "c2-submit-2")
        self.assertEqual(got["demo-source.zip"], "demo")
        self.assertEqual(got["demo.zip"], "")
        self.assertEqual(got["x-source.zip.tmp"], "")


class KeepNewestTests(_Share):
    def test_only_the_newest_three_per_subject_stay_and_nothing_else_is_touched(self) -> None:
        zips = self.dll_zips(6)
        lone = self.zip("um-geometry-3-1234abcd-source.zip", age_hours=900)
        other = self.zip("gpuev-2cf34419-um1-app.zip", age_hours=900)
        nested = self.zip(f"{DLL}-{_sha(90)}-source.zip", age_hours=999, folder=self.inbox / "sub")
        moved = self.zip(f"{DLL}-{_sha(91)}-source.zip", age_hours=999, folder=self.processed)
        r = self.retain()
        self.assertEqual(r["state"], "OK")
        left = self.names()
        self.assertEqual({p.name for p in zips[3:]} | {lone.name, other.name, "sub"}, left)
        self.assertEqual(sorted(d["name"] for d in r["deleted"]), sorted(p.name for p in zips[:3]))
        self.assertEqual(r["bytesFreed"], 3 * 1024)
        self.assertTrue(nested.exists(), "a file below inbox\\ is never a candidate")
        self.assertTrue(moved.exists(), "a file outside inbox\\ is never a candidate")

    def test_keep_newest_is_a_named_parameter(self) -> None:
        zips = self.dll_zips(4)
        r = self.retain("-KeepNewest 1")
        self.assertEqual(self.names(), {zips[3].name})
        self.assertEqual(len(r["deleted"]), 3)

    def test_at_or_under_the_bound_nothing_is_read_or_deleted(self) -> None:
        zips = self.dll_zips(3)
        r = self.retain()
        self.assertEqual(r["state"], "NOTHING")
        self.assertEqual(self.names(), {p.name for p in zips})

    def test_dry_run_deletes_nothing_and_lists_the_plan(self) -> None:
        zips = self.dll_zips(5)
        r = self.retain("-DryRun")
        self.assertEqual(r["state"], "DRY_RUN")
        self.assertEqual(self.names(), {p.name for p in zips})
        self.assertEqual(sorted(d["name"] for d in r["deleted"]), sorted(p.name for p in zips[:2]))
        self.assertEqual(r["bytesPlanned"], 2 * 1024)
        self.assertEqual(r["bytesFreed"], 0)


class ProtectionTests(_Share):
    def test_a_zip_a_running_marker_names_survives(self) -> None:
        zips = self.dll_zips(5)
        oldest_stem = zips[0].name[: -len("-source.zip")]
        (self.running / "other.started.json").write_text(json.dumps({"jobId": "other", "sourceInboxPath": f"inbox\\{oldest_stem}-source.zip"}), encoding="ascii")
        r = self.retain()
        self.assertIn(zips[0].name, self.names())
        self.assertNotIn(zips[1].name, self.names())
        self.assertEqual(r["protected"], [zips[0].name])

    def test_a_zip_whose_job_is_running_by_marker_name_survives(self) -> None:
        zips = self.dll_zips(5)
        (self.running / f"{zips[1].name[: -len('-source.zip')]}.started.json.tmp").write_text("{}", encoding="ascii")
        self.retain()
        self.assertIn(zips[1].name, self.names())
        self.assertNotIn(zips[0].name, self.names())

    def test_a_zip_a_queued_job_or_claim_names_survives(self) -> None:
        zips = self.dll_zips(6)
        (self.inbox / "stage-x.job.ps1").write_text(f"$Archive = Join-Path $Root 'inbox\\{zips[0].name}'\n", encoding="ascii")
        (self.inbox / f"{zips[1].name[: -len('-source.zip')]}.meta.json").write_text('{"jobId":"j","nonce":"n"}', encoding="ascii")
        (self.inbox / f"{zips[2].name}.0123abcd.sidepart").write_bytes(b"p")
        self.retain()
        left = self.names()
        for p in zips[:3]:
            self.assertIn(p.name, left)

    def test_a_zip_a_lease_names_survives(self) -> None:
        zips = self.dll_zips(5)
        (self.share / "slot-holders").mkdir()
        (self.share / "slot-holders" / "h1.acquired.json").write_text(json.dumps({"jobId": zips[0].name[: -len("-source.zip")]}), encoding="ascii")
        (self.share / "notafter").mkdir()
        (self.share / "notafter" / f"{zips[1].name[: -len('-source.zip')]}.json").write_text("{}", encoding="ascii")
        self.retain()
        self.assertIn(zips[0].name, self.names())
        self.assertIn(zips[1].name, self.names())

    def test_the_current_invocation_names_survive(self) -> None:
        zips = self.dll_zips(5)
        self.retain(f"-ProtectName @({_q(self.tmp / 'local' / zips[0].name)}) -ProtectJobId '{zips[1].name[: -len('-source.zip')]}'")
        self.assertIn(zips[0].name, self.names())
        self.assertIn(zips[1].name, self.names())


class FailClosedTests(_Share):
    def test_a_missing_running_folder_deletes_nothing(self) -> None:
        zips = self.dll_zips(5)
        self.running.rmdir()
        r = self.retain()
        self.assertEqual(r["state"], "FAIL_CLOSED")
        self.assertIn("running", r["reason"])
        self.assertEqual(self.names(), {p.name for p in zips})

    def _locked(self, path: Path) -> dict:
        # The hook opens the file with no sharing after the candidates were listed, so the protection read fails.
        return self.retain(
            "-TestHookBeforeProtectionRead { $global:held = [IO.File]::Open(" + _q(path) + ", 'Open', 'ReadWrite', 'None') }",
            prelude="")

    def test_an_unreadable_job_script_deletes_nothing(self) -> None:
        zips = self.dll_zips(5)
        job = self.inbox / "q.job.ps1"
        job.write_text("Write-Output 1\n", encoding="ascii")
        r = self._locked(job)
        self.assertEqual(r["state"], "FAIL_CLOSED")
        self.assertEqual(r["deleted"], [])
        self.assertTrue(all(p.exists() for p in zips))

    def test_an_unreadable_running_marker_deletes_nothing(self) -> None:
        zips = self.dll_zips(5)
        marker = self.running / "q.started.json"
        marker.write_text("{}", encoding="ascii")
        r = self._locked(marker)
        self.assertEqual(r["state"], "FAIL_CLOSED")
        self.assertTrue(all(p.exists() for p in zips))

    def test_an_unreadable_lease_deletes_nothing(self) -> None:
        zips = self.dll_zips(5)
        (self.share / "slot-holders").mkdir()
        lease = self.share / "slot-holders" / "h.acquired.json"
        lease.write_text("{}", encoding="ascii")
        r = self._locked(lease)
        self.assertEqual(r["state"], "FAIL_CLOSED")
        self.assertTrue(all(p.exists() for p in zips))

    def test_a_failed_delete_keeps_that_file_and_reports_it(self) -> None:
        zips = self.dll_zips(5)
        r = self.retain("-Remover { param($Path) if ($Path -like '*" + _sha(0) + "*') { throw 'locked' }; Remove-Item -LiteralPath $Path -Force }")
        self.assertEqual(r["state"], "OK")
        self.assertIn(zips[0].name, self.names())
        self.assertNotIn(zips[1].name, self.names())
        self.assertEqual([f["name"] for f in r["failed"]], [zips[0].name])


class UmRunEndToEndTests(_Share):
    def run_um(self, *extra: str) -> subprocess.CompletedProcess:
        local = self.tmp / "local"
        local.mkdir(exist_ok=True)
        job = local / "demo.job.ps1"
        job.write_text("Write-Output 'hi'\n", encoding="utf-8")
        side = local / "demo-source.zip"
        side.write_bytes(os.urandom(2048))
        return subprocess.run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(UM_RUN),
             "-ScriptPath", str(job), "-AgentShare", str(self.share), "-SideFile", str(side), "-JobId", "demo",
             "-TimeoutSec", "1", "-PollSeconds", "1", "-MaxQueueWaitSec", "1", *extra],
            capture_output=True, text=True, timeout=240)

    def test_a_submission_with_a_side_file_bounds_the_inbox_source_zips(self) -> None:
        zips = self.dll_zips(5)
        proc = self.run_um()
        out = proc.stdout + proc.stderr
        left = self.names()
        self.assertNotIn(zips[0].name, left, out)
        self.assertNotIn(zips[1].name, left, out)
        for p in zips[2:]:
            self.assertIn(p.name, left, out)
        self.assertIn("demo-source.zip", left, out)
        self.assertIn("UMRUN_SIDEFILE_RETENTION state=OK keepNewest=3", out)

    def test_keep_newest_zero_turns_it_off(self) -> None:
        zips = self.dll_zips(5)
        proc = self.run_um("-SideFileKeepNewest", "0")
        left = self.names()
        self.assertTrue(all(p.name in left for p in zips), proc.stdout + proc.stderr)
        self.assertNotIn("UMRUN_SIDEFILE_RETENTION", proc.stdout + proc.stderr)

    def test_a_running_job_naming_an_old_zip_keeps_it_end_to_end(self) -> None:
        zips = self.dll_zips(5)
        (self.running / f"{zips[0].name[: -len('-source.zip')]}.started.json").write_text("{}", encoding="ascii")
        proc = self.run_um()
        left = self.names()
        self.assertIn(zips[0].name, left, proc.stdout + proc.stderr)
        self.assertNotIn(zips[1].name, left, proc.stdout + proc.stderr)


class AdversaryE3b86d3eTests(_Share):
    """One RED test per finding of adversary pass e3b86d3e (A1-A9, A11), each fed the finding's own input shape."""

    def run_um(self, job_body: str, side_name: str, job_id: str, *extra: str) -> subprocess.CompletedProcess:
        local = self.tmp / "local"
        local.mkdir(exist_ok=True)
        job = local / f"{job_id}.job.ps1"
        job.write_text(job_body, encoding="utf-8")
        side = local / side_name
        side.write_bytes(os.urandom(2048))
        return subprocess.run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(UM_RUN),
             "-ScriptPath", str(job), "-AgentShare", str(self.share), "-SideFile", str(side), "-JobId", job_id,
             "-TimeoutSec", "1", "-PollSeconds", "1", "-MaxQueueWaitSec", "1", *extra],
            capture_output=True, text=True, timeout=240)

    def test_A1_an_incoming_zip_of_the_same_subject_counts_against_the_budget(self) -> None:
        zips = self.dll_zips(3)
        stem = f"{DLL}-{_sha(4)}"
        proc = self.run_um("Write-Output 1\n", f"{stem}-source.zip", stem)
        left = sorted(n for n in self.names() if n.endswith("-source.zip"))
        self.assertEqual(left, sorted([zips[1].name, zips[2].name, f"{stem}-source.zip"]), proc.stdout + proc.stderr)

    def test_A2_the_job_this_call_drops_protects_the_archive_it_names(self) -> None:
        zips = [self.zip(f"build-0000000{i}-source.zip", age_hours=10 * (5 - i)) for i in range(1, 5)]
        body = f"Get-Item -LiteralPath '{self.inbox / zips[0].name}' -ErrorAction Stop\n"
        proc = self.run_um(body, "manifest.json", "inspect")
        self.assertIn(zips[0].name, self.names(), proc.stdout + proc.stderr)

    def test_A3_an_in_flight_job_temp_protects_the_archive_it_names(self) -> None:
        zips = [self.zip(f"build-0000000{i}-source.zip", age_hours=10 * (5 - i)) for i in range(1, 5)]
        nonce = "0123456789abcdef0123456789abcdef"
        (self.inbox / "inspect.meta.json").write_text('{"jobId":"inspect","nonce":"%s"}' % nonce, encoding="ascii")
        (self.inbox / f"inspect.{nonce}.job.tmp").write_text(
            f"Get-Item -LiteralPath '{self.inbox / zips[0].name}' -ErrorAction Stop\n", encoding="ascii")
        self.retain()
        self.assertIn(zips[0].name, self.names())

    def test_A4_a_drop_that_claims_a_victim_after_the_scan_gets_it_back(self) -> None:
        zips = [self.zip(f"build-0000000{i}-source.zip", age_hours=10 * (5 - i)) for i in range(1, 5)]
        claim = self.inbox / "build-00000001.meta.json"
        r = self.retain("-TestHookAfterRetire { Set-Content -LiteralPath " + _q(claim) +
                        " -Value '{\"jobId\":\"build-00000001\",\"nonce\":\"n\"}' -Encoding ascii }")
        self.assertIn(zips[0].name, self.names(), r)
        self.assertEqual(r["deleted"], [])
        self.assertFalse(any(n.endswith(".retire") for n in self.names()), self.names())

    def test_A5_a_linked_inbox_deletes_nothing(self) -> None:
        target = self.tmp / "old-inbox"
        target.mkdir()
        zips = [self.zip(f"build-0000000{i}-source.zip", age_hours=10 * (5 - i), folder=target) for i in range(1, 5)]
        self.inbox.rmdir()
        mk = subprocess.run(["cmd", "/c", "mklink", "/J", str(self.inbox), str(target)], capture_output=True, text=True)
        self.assertEqual(mk.returncode, 0, mk.stdout + mk.stderr)
        r = self.retain()
        self.assertEqual(r["state"], "FAIL_CLOSED", r)
        self.assertTrue(all(p.exists() for p in zips))

    def test_A5_a_linked_running_folder_deletes_nothing(self) -> None:
        zips = self.dll_zips(5)
        target = self.tmp / "elsewhere"
        target.mkdir()
        self.running.rmdir()
        mk = subprocess.run(["cmd", "/c", "mklink", "/J", str(self.running), str(target)], capture_output=True, text=True)
        self.assertEqual(mk.returncode, 0, mk.stdout + mk.stderr)
        r = self.retain()
        self.assertEqual(r["state"], "FAIL_CLOSED", r)
        self.assertTrue(all(p.exists() for p in zips))

    def test_A6_a_drop_refused_at_its_pre_checks_leaves_the_inbox_alone(self) -> None:
        zips = [self.zip(f"build-0000000{i}-source.zip", age_hours=10 * (5 - i)) for i in range(1, 5)]
        (self.share / "outbox" / "already-done.result.json").write_text("{}", encoding="ascii")
        proc = self.run_um("Write-Output 1\n", "manifest.json", "already-done")
        self.assertTrue(all(p.exists() for p in zips), proc.stdout + proc.stderr)
        self.assertIn("UMRUN_SIDEFILE_RETENTION state=SKIPPED", proc.stdout + proc.stderr)

    def test_A7_an_upper_case_suffix_is_a_candidate(self) -> None:
        zips = [self.zip(f"build-0000000{i}-SOURCE.ZIP", age_hours=10 * (5 - i)) for i in range(1, 5)]
        r = self.retain()
        self.assertEqual([d["name"] for d in r["deleted"]], [zips[0].name])
        self.assertNotIn(zips[0].name, self.names())

    def test_A8_the_pass_is_bounded_and_deletes_nothing_past_its_bound(self) -> None:
        zips = self.dll_zips(5)
        r = self.retain("-MaxSeconds 1 -TestHookBeforeProtectionRead { Start-Sleep -Seconds 2 }")
        self.assertEqual(r["state"], "TIMEOUT", r)
        self.assertTrue(all(p.exists() for p in zips))

    def test_A8_a_cancelled_pass_restores_what_it_retired(self) -> None:
        zips = self.dll_zips(5)
        r = self.retain("-Cancel $c -TestHookAfterRetire { $c['cancel'] = $true }",
                        prelude="$c = [hashtable]::Synchronized(@{ cancel = $false })\n")
        self.assertEqual(r["state"], "TIMEOUT", r)
        self.assertEqual(r["deleted"], [])
        self.assertTrue(all(p.exists() for p in zips))
        self.assertFalse(any(n.endswith(".retire") for n in self.names()))

    def test_A9_a_non_terminating_remover_error_is_a_failure_and_hook_output_does_not_leak(self) -> None:
        zips = self.dll_zips(5)
        r = self.retain("-Remover { param($Path) Write-Error 'locked' -ErrorAction Continue } "
                        "-TestHookBeforeProtectionRead { 'hook output' }")
        self.assertEqual(r["bytesFreed"], 0, r)
        self.assertEqual(r["deleted"], [])
        self.assertEqual(len(r["failed"]), 2)

    def test_A11_a_trailing_newline_is_not_a_source_zip_name(self) -> None:
        proc = self.pwsh("Write-Output ('S=' + [string](Get-UmRunSideFileSubject -Name \"build-00000001-source.zip`n\"))\n")
        self.assertIn("S=", proc.stdout)
        self.assertEqual([l for l in proc.stdout.splitlines() if l.startswith("S=")], ["S="])

    def test_a_retired_file_left_by_a_dead_pass_gets_its_name_back(self) -> None:
        name = f"{DLL}-{_sha(7)}-source.zip"
        stale = self.inbox / f"{name}.20200101000000.{'a' * 32}.retire"
        stale.write_bytes(b"z")
        self.retain()
        self.assertIn(name, self.names())
        self.assertFalse(stale.exists())


if __name__ == "__main__":
    unittest.main()
