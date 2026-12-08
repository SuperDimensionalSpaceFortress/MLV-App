"""Tests for UM-PRESENTMON-ORPHAN-SWEEP-1 (round 1): a leftover PresentMon ETW session can never silently starve a capture.

CLASS: before a capture starts, no orphaned PresentMon ETW session can remain on the host; a capture that loses events says so with a typed token; the sweep never touches a
live capture.
Source: lane-UM-PRESENTMON-NOCSV-DIAG-1 r1 (Ultra-Magnus, 2026-10-03). An orphaned default-named `PresentMon` real-time ETW session (left by an earlier killed PresentMon) made
every OTHER-named PresentMon session lose all of its events (15-17k "ETW events were lost" per 12 s), so no CSV was ever written; UM-PRESENTMON-STOP-1 gave each job a unique
--session_name, so the job's own --stop_existing_session no longer cleared the orphan. The same diagnostic inferred that a kill_fallback leaves the job's own MLVAttr3-* session
orphaned too.

  1. Start-PresentMonCapture sweeps, before the spawn, the default `PresentMon` session and every `MLVAttr3-*` session that `logman query -ets` lists -- only when NO live PresentMon
     capture is on the host (a live one may own a capture; the sweep then records that it did not run). "Live" is every `PresentMon*` process except one positively identified as the
     owner's service (UM-SWEEP-OWNER-PRESENTMONSERVICE-1: a registered Windows service's pid) or a readable-path non-capture image; an unidentified one is live. Each termination goes through the pinned PresentMon's own
     --terminate_existing_session (the job's existing helper); `logman stop <name> -ets` runs only for a session still listed after that, and what remains is recorded.
     Every action and exit code lands in presentmon-capture.json (orphanSweep) and the trace;
  2. a job-issued Kill() is followed by the terminate of the job's own named session, in both stop paths, so a killed capture cannot orphan it;
  3. PresentMon's stderr saying "ETW events were lost" is a typed PRESENTMON_EVENTS_LOST detail in presentmon-capture.json and in the PresentMon reason of the failure terminals.
  4. BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1 (Bachelor, 2026-10-27): a live PresentMon* that is no capture image (Intel's PresentMonService, a child of IntelGraphicsSoftware.Service.exe, no
     registered service, path unreadable) skipped the WHOLE sweep on every leg, so the MLVAttr3-* session a lease tree-kill left at 20:06:20Z starved 16 of 16 later cuda captures. Only a capture
     image can own an MLVAttr3-* session: with no capture image alive the sweep runs in scope harness_sessions (MLVAttr3-* only; the default session is left and recorded in `deferred`), and its
     re-checks stop only for a capture image. A sweep that did not leave the host clean is a typed PRESENTMON_ORPHAN_SWEEP_INCOMPLETE detail on the display-report failure reason.
     r2 (Dot advisory on #707, hub-confirmed): "no capture image" was a NAME test, so a second harness's live PresentMon-custom (a permitted -PresentMonName) was no blocker and the sweep stopped
     its live MLVAttr3-* capture. A live process now leaves the harness_sessions blockers only on POSITIVE identity (a registered service, or image PresentMonService under
     IntelGraphicsSoftware.Service.exe per Win32_Process); a failed parent read, a readable path alone or any other name is a blocker. newlyListed compares with the FULL initial listing.

The job's text is EXECUTED (real slices of the generator's template run in pwsh against stubs: a .cmd PresentMon, function stubs for Get-Process and logman); the module's own
functions are called directly. Every item has a mutation test.
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene.test_dual_venue_evidence import GENERATOR, OWNER_CLIP, PWSH, lf, requires_windows_pwsh
from tools.repo_hygiene.test_dve_leg_terminals import MODULE, TEMPLATE, SliceHarness, _slice, gpu_summary_fn, presentmon_functions, um_run_log, wait_block
from tools.repo_hygiene.test_dve_presentmon_evidence import PARSE_END, PARSE_START, SIX_FRAMES, UM2_GPU_SUMMARY, UM2_REASON, _StopHarness


def run_pwsh(args: list[str], env_extra: dict | None = None, timeout: int = 600) -> subprocess.CompletedProcess:
    """Run pwsh and decode stdout/stderr as UTF-8 regardless of Windows ANSI/OEM code page (e.g. cp1252)."""
    env = dict(os.environ)
    env.update(env_extra or {})
    return subprocess.run(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", *args],
        capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout, env=env,
    )

STUB_EXE = "PresentMon-stub.cmd"
UNREADABLE = "<path getter throws>"
SESSION_THROWS = "<session getter throws>"
# r8 (r7 adversary A1): a creation stamp read DURING the sweep -- the probe's clock at the first read of any LATE stamp (after the sweep recorded its start), one instant for every read
LATE = "<stamped during the sweep>"
# r8 (hosted shard 6/8 on 6d30ac14): the probe's own $PID is a real pid; when it equals a fixture pid the job takes that fixture process for itself and the verdict is wrong. The probe
# exits with this code before it does anything, and run_start runs it again (a new pwsh, a new pid)
PID_COLLISION_EXIT = 97
PID_COLLISION_ATTEMPTS = 5
JOB_IMAGE = "C:\\pwsh\\pwsh.exe"
NEW_MODULE_FUNCTIONS = ("Get-AttrCudaPresentMonOrphanSessionName", "Get-AttrCudaEtsSessionListing", "Invoke-AttrCudaLogman", "Stop-AttrCudaEtsSession", "Get-AttrCudaTextEncodingFromHead",
                        "Get-AttrCudaPresentMonEventsLost", "Add-AttrCudaPresentMonEventsLostDetail", "Add-AttrCudaPresentMonEventsLostDetailToReport",
                        "Add-AttrCudaPresentMonOrphanSweepDetailToReport", "Write-AttrCudaPresentMonOwnerRecord", "Start-AttrCudaMonotonicClock",
                        "Wait-AttrCudaChildProcessExit", "Publish-AttrCudaFileReplace")
OPEN = "UM-PRESENTMON-ORPHAN-SWEEP-1 >>>"
CLOSE = "UM-PRESENTMON-ORPHAN-SWEEP-1 <<<"

# The shape of the real stderr line, from the diagnostic's per-arm stderr files (count only; nothing else of the evidence is reproduced).
LOST_LINE = "warning: 15318 ETW events were lost.\n"

# The byte shape of the REAL PresentMon stderr of the diagnostic's per-arm files (A1-named-dwm.stderr.txt, 862 bytes): UTF-16LE with a FF FE BOM and CRLF line ends. The text is PresentMon's own
# warning wording (no footage, no paths); the same text re-encoded here is byte-for-byte that file (checked once by hand against the diagnostic's artifact, sha256 in the PR body).
REAL_STDERR_TEXT = ("warning: --no_console_stats added because stdout does not support statistics reporting.\r\n"
                    "warning: PresentMon requires elevated privilege in order to query processes that are\r\n"
                    "         short-running or started on another account.  Without it, those processes will\r\n"
                    "         be listed as '<unknown>' and they can't be targeted by --process_name nor trigger\r\n"
                    "         --terminate_on_proc_exit.\r\n"
                    "warning: 15318 ETW events were lost.\r\n")
REAL_STDERR_UTF16LE = REAL_STDERR_TEXT.encode("utf-16")  # Python's "utf-16" on little-endian hosts writes the FF FE BOM

LOGMAN_HEADER = ("Data Collector Set                      Type                          Status\n"
                 "-------------------------------------------------------------------------------\n")
LOGMAN_FOOTER = "\nThe command completed successfully.\n"


def ps(path: Path) -> str:
    return str(path).replace("'", "''")


def ps_quote(value: str) -> str:
    return "'" + value.replace("'", "''") + "'"


def listing(*names: str) -> str:
    # the real layout (UM, 2026-10-03, 00-logman-ets-start.txt): a name shorter than the 40-column field is padded to it; a wider one is printed in full and followed by ONE space
    return LOGMAN_HEADER + "".join(f"{n.ljust(40) if len(n) < 40 else n + ' '}Trace                         Running\n" for n in names) + LOGMAN_FOOTER


def write_logman_stub(d: Path, ps_body: str) -> Path:
    """An executable `logman` for the wrappers (they run a bounded child process, not a function): a .cmd shim around a pwsh stub script that gets logman's arguments in $args."""
    (d / "logman-stub.ps1").write_text(ps_body, encoding="utf-8")
    shim = d / "logman-stub.cmd"
    shim.write_text(f'@echo off\r\n"{PWSH}" -NoLogo -NoProfile -NonInteractive -File "{d / "logman-stub.ps1"}" %*\r\nexit /b %ERRORLEVEL%\r\n', encoding="ascii")
    return shim


def mutate(text: str, old: str, new: str) -> str:
    assert text.count(old) == 1, f"the mutation anchor must exist exactly once: {old!r}"
    return text.replace(old, new, 1)


def ps_function(text: str, name: str) -> str:
    """One top-level function of the job's text, from `function <name>` up to the next top-level function."""
    start = text.index(f"\nfunction {name}(") + 1
    return text[start:text.index("\nfunction ", start)] + "\n"


# --------------------------------------------------------------------------------------------------------------------- module functions
@requires_windows_pwsh
class ModuleFunctionTests(unittest.TestCase):
    """Items 1 and 3, the module's own functions, called directly (the job embeds them verbatim)."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="um-orphan-mod-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)

    def call(self, body: str, module_text: str | None = None) -> dict:
        module = MODULE
        if module_text is not None:
            module = self.tmp / "AttrCudaArtifacts.psm1"
            module.write_text(module_text, encoding="utf-8")
        proc = run_pwsh(["-Command", f"$ErrorActionPreference = 'Stop'\nImport-Module '{ps(module)}' -Force\n{body}"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        line = next(l for l in proc.stdout.splitlines() if l.startswith("JSON="))
        return json.loads(line[len("JSON="):])

    def names(self, text: str, module_text: str | None = None) -> list[str]:
        src = self.tmp / "listing.txt"
        src.write_text(text, encoding="utf-8")
        got = self.call(f"$r = @(Get-AttrCudaPresentMonOrphanSessionName -ListingText ([IO.File]::ReadAllText('{ps(src)}')))\nWrite-Output ('JSON=' + (ConvertTo-Json -InputObject $r -Compress))", module_text)
        return got

    def test_the_default_session_and_every_mlvattr3_session_are_the_candidates(self) -> None:
        got = self.names(listing("PresentMon", "MLVAttr3-playback-attr-3-cuda-abc-20261002-163000", "mlvattr3-lower-case-job", "Circular Kernel Context Logger", "EventLog-System"))
        self.assertEqual(got, ["PresentMon", "MLVAttr3-playback-attr-3-cuda-abc-20261002-163000", "mlvattr3-lower-case-job"])

    def test_an_unrelated_session_is_never_a_candidate(self) -> None:
        got = self.names(listing("PresentMonitor2", "PresentMon_other", "NT Kernel Logger", "MyMLVAttr3-x", "SomeoneElsesCapture"))
        self.assertEqual(got, [])

    def test_the_listing_boilerplate_is_never_a_candidate(self) -> None:
        self.assertEqual(self.names(LOGMAN_HEADER + LOGMAN_FOOTER), [])
        self.assertEqual(self.names(""), [])

    # --- UM-SWEEP-WIDE-NAME-PIN-1: real logman prints a name wider than its 40-column field in full, then ONE space (00-logman-ets-start.txt of the diagnostic); every real MLVAttr3-<jobId> is that wide
    WIDE_JOB_SESSION = "MLVAttr3-playback-attr-3-cuda-ultra-magnus-20261003T041500Z-0123456789abcdef"

    def test_a_wide_session_name_followed_by_one_space_is_a_candidate(self) -> None:
        self.assertGreater(len(self.WIDE_JOB_SESSION), 40)
        text = listing("PresentMon", self.WIDE_JOB_SESSION)
        self.assertIn(self.WIDE_JOB_SESSION + " Trace", text, "the fixture is the real layout: one space after a wide name")
        self.assertEqual(self.names(text), ["PresentMon", self.WIDE_JOB_SESSION])

    def test_mutation_a_two_space_separator_would_miss_every_real_wide_orphan(self) -> None:
        module = MODULE.read_text(encoding="utf-8")
        anchor = "(PresentMon|MLVAttr3-[A-Za-z0-9_-]+)\\s+\\S"
        self.assertEqual(module.count(anchor), 1, "the mutation anchor must exist exactly once")
        mutated = module.replace(anchor, "(PresentMon|MLVAttr3-[A-Za-z0-9_-]+)\\s{2,}\\S", 1)
        self.assertEqual(self.names(listing(self.WIDE_JOB_SESSION), module_text=mutated), [], "the mutation loses the orphan")
        self.assertEqual(self.names(listing(self.WIDE_JOB_SESSION)), [self.WIDE_JOB_SESSION])

    def test_a_session_is_listed_once(self) -> None:
        self.assertEqual(self.names(listing("PresentMon", "PresentMon")), ["PresentMon"])

    def test_mutation_a_looser_match_would_sweep_a_stranger(self) -> None:
        module = MODULE.read_text(encoding="utf-8")
        anchor = "(PresentMon|MLVAttr3-[A-Za-z0-9_-]+)\\s+\\S"
        self.assertEqual(module.count(anchor), 1, "the mutation anchor must exist exactly once")
        mutated = module.replace(anchor, "(PresentMon\\w*|MLVAttr3-[A-Za-z0-9_-]+)\\s+\\S", 1)
        self.assertEqual(self.names(listing("PresentMonitor2"), module_text=mutated), ["PresentMonitor2"])

    def test_mutation_a_stop_wrapper_without_its_name_guard_would_stop_a_stranger(self) -> None:
        module = MODULE.read_text(encoding="utf-8")
        anchor = "-cnotmatch '^([Pp][Rr][Ee][Ss][Ee][Nn][Tt][Mm][Oo][Nn]|[Mm][Ll][Vv][Aa][Tt][Tt][Rr]3-[A-Za-z0-9_-]+)\\z'"
        self.assertEqual(module.count(anchor), 1, "the mutation anchor must exist exactly once")
        marker = self.tmp / "stops.log"
        stub = write_logman_stub(self.tmp, f"Add-Content -LiteralPath '{ps(marker)}' -Value ($args[1])\nexit 0\n")
        got = self.call(f"$r = Stop-AttrCudaEtsSession -SessionName 'NT Kernel Logger' -LogmanPath '{ps(stub)}'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Compress))",
                        module_text=module.replace(anchor, "-notmatch '.'", 1))
        self.assertEqual(got["exitCode"], 0)
        self.assertIn("NT Kernel Logger", marker.read_text(encoding="utf-8"), "the guard is what keeps the wrapper off other people's sessions")

    def test_p4_a3_stop_wrapper_refuses_non_ascii_lookalikes(self) -> None:
        stub = write_logman_stub(self.tmp, "exit 0\n")
        for bad in ("MLVAttr3-job-\u212a", "PresentMon\u017f", "pre\u017fentMon"):
            got = self.call(f"$r = Stop-AttrCudaEtsSession -SessionName {ps_quote(bad)} -LogmanPath '{ps(stub)}'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Compress))")
            self.assertIn("refused", str(got.get("error")), (bad, got))

    def lost(self, stderr: bytes | None, module_text: str | None = None) -> dict:
        path = self.tmp / "stderr.txt"
        if stderr is not None:
            path.write_bytes(stderr)
        return self.call(f"$r = Get-AttrCudaPresentMonEventsLost -StderrPath '{ps(path)}'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Depth 4 -Compress))", module_text)

    # --- r2 (sol blocker 3): the REAL stderr is UTF-16LE with a BOM -- PresentMon's stderr redirected by Start-Process under Windows PowerShell's console codepage
    def test_the_real_um_stderr_shape_utf16le_with_a_bom_is_a_typed_events_lost_detail(self) -> None:
        self.assertEqual(REAL_STDERR_UTF16LE[:2], b"\xff\xfe")
        got = self.lost(REAL_STDERR_UTF16LE)
        self.assertTrue(got["detected"], got)
        self.assertEqual((got["messages"], got["maxReported"]), (1, 15318))
        self.assertTrue(got["detail"].startswith("PRESENTMON_EVENTS_LOST"), got["detail"])

    def test_utf16le_without_a_bom_is_decoded_too(self) -> None:
        got = self.lost(REAL_STDERR_TEXT.encode("utf-16-le"))
        self.assertEqual((got["detected"], got["maxReported"]), (True, 15318))

    def test_utf16be_with_a_bom_is_decoded_too(self) -> None:
        got = self.lost(b"\xfe\xff" + REAL_STDERR_TEXT.encode("utf-16-be"))
        self.assertEqual((got["detected"], got["maxReported"]), (True, 15318))

    def test_utf8_with_a_bom_is_decoded_too(self) -> None:
        got = self.lost(b"\xef\xbb\xbf" + REAL_STDERR_TEXT.encode("utf-8"))
        self.assertEqual((got["detected"], got["maxReported"]), (True, 15318))

    def test_an_ascii_stderr_is_decoded(self) -> None:
        got = self.lost(REAL_STDERR_TEXT.encode("ascii"))
        self.assertEqual((got["detected"], got["maxReported"]), (True, 15318))

    def test_a_clean_utf16le_stderr_detects_nothing(self) -> None:
        self.assertFalse(self.lost("warning: --no_console_stats added because stdout does not support statistics reporting.\r\n".encode("utf-16"))["detected"])

    @staticmethod
    def big_utf16le_with_a_stray_byte() -> bytes:
        # the read keeps only the last 256 KB. A stream cut inside a code unit (a write in flight) has an odd length, so the tail's start falls on an odd byte unless it is aligned: every character
        # after it would shift by one byte and read as noise
        padding = ("x" * 99 + "\r\n") * 4000
        data = (padding + REAL_STDERR_TEXT).encode("utf-16") + b"\x0d"
        assert len(data) > 262144 + 1000 and len(data) % 2 == 1 and (len(data) - 262144) % 2 == 1
        return data

    def test_a_utf16le_stream_bigger_than_the_bound_is_read_from_a_code_unit_boundary(self) -> None:
        got = self.lost(self.big_utf16le_with_a_stray_byte())
        self.assertEqual((got["detected"], got["maxReported"]), (True, 15318))

    def test_a_big_clean_utf16le_stream_detects_nothing(self) -> None:
        self.assertFalse(self.lost((("x" * 99 + "\r\n") * 4000).encode("utf-16") + b"\x0d")["detected"])

    def test_mutation_utf8_only_decoding_misses_the_real_stderr_again(self) -> None:
        module = MODULE.read_text(encoding="utf-8")
        anchor = "$text = $encoding.encoding.GetString($buffer, 0, $read)"
        self.assertEqual(module.count(anchor), 1, "the mutation anchor must exist exactly once")
        mutated = module.replace(anchor, "$text = [Text.UTF8Encoding]::new($false).GetString($buffer, 0, $read)", 1)
        self.assertFalse(self.lost(REAL_STDERR_UTF16LE, module_text=mutated)["detected"], "the UM state of 2026-10-03: the observed failure carried no PRESENTMON_EVENTS_LOST detail")

    def test_mutation_an_unaligned_tail_reads_as_noise(self) -> None:
        module = MODULE.read_text(encoding="utf-8")
        anchor = "$start += ($encoding.codeUnitBytes - ($start % $encoding.codeUnitBytes))"
        self.assertEqual(module.count(anchor), 1, "the mutation anchor must exist exactly once")
        self.assertFalse(self.lost(self.big_utf16le_with_a_stray_byte(), module_text=module.replace(anchor, "$null = $start", 1))["detected"])

    def test_the_um_stderr_line_is_a_typed_events_lost_detail(self) -> None:
        got = self.lost(LOST_LINE.encode("ascii"))
        self.assertTrue(got["detected"])
        self.assertEqual((got["messages"], got["maxReported"]), (1, 15318))
        self.assertTrue(got["detail"].startswith("PRESENTMON_EVENTS_LOST"), got["detail"])
        self.assertIn("15318", got["detail"])

    def test_repeated_lines_report_the_message_count_and_the_largest_count(self) -> None:
        got = self.lost(b"warning: 200 ETW events were lost.\nsomething else\nwarning: 17433 ETW events were lost.\nwarning: 90 ETW events were lost.\n")
        self.assertEqual((got["detected"], got["messages"], got["maxReported"]), (True, 3, 17433))

    def test_a_clean_stderr_detects_nothing(self) -> None:
        got = self.lost(b"")
        self.assertEqual((got["detected"], got["messages"], got["maxReported"], got["detail"]), (False, 0, None, None))
        got = self.lost(b"Started recording.\nStopped recording.\n")
        self.assertFalse(got["detected"])

    def test_a_missing_stderr_detects_nothing_and_never_throws(self) -> None:
        got = self.lost(None)
        self.assertFalse(got["detected"])

    def test_a_loss_older_than_the_bound_is_not_mistaken_for_the_tail(self) -> None:
        # the read is bounded to the stream's tail (like the publish); a loss inside the tail is found, one before it is not claimed
        got = self.lost(b"x" * 400000 + LOST_LINE.encode("ascii"))
        self.assertTrue(got["detected"])

    def test_mutation_a_changed_pattern_loses_the_detail_again(self) -> None:
        module = MODULE.read_text(encoding="utf-8")
        self.assertEqual(module.count("ETW events were lost"), 1, "the mutation anchor must exist exactly once")
        mutated = module.replace("ETW events were lost", "ETW events were found", 1)
        self.assertFalse(self.lost(LOST_LINE.encode("ascii"), module_text=mutated)["detected"], "the UM state of 2026-10-03: a recurrence reads as 'output does not exist'")

    def with_detail(self, reason: str | None, events: dict | None) -> str:
        ev = "$null" if events is None else "[pscustomobject]@{ detected = $%s; detail = 'PRESENTMON_EVENTS_LOST: 12 lost' }" % ("true" if events["detected"] else "false")
        r = "$null" if reason is None else "'" + reason.replace("'", "''") + "'"
        proc = run_pwsh(["-Command", f"$ErrorActionPreference = 'Stop'\nImport-Module '{ps(MODULE)}' -Force\n$r = Add-AttrCudaPresentMonEventsLostDetail -Reason {r} -EventsLost ({ev})\nWrite-Output ('OUT=' + $r)"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return next(l for l in proc.stdout.splitlines() if l.startswith("OUT="))[4:]

    def test_the_reason_gains_the_typed_detail_when_events_were_lost(self) -> None:
        out = self.with_detail("PresentMon output does not exist: X", {"detected": True})
        self.assertTrue(out.startswith("PresentMon output does not exist: X"), out)
        self.assertIn("PRESENTMON_EVENTS_LOST: 12 lost", out)

    def test_the_reason_is_unchanged_without_a_loss_or_without_evidence(self) -> None:
        self.assertEqual(self.with_detail("PresentMon output does not exist: X", {"detected": False}), "PresentMon output does not exist: X")
        self.assertEqual(self.with_detail("PresentMon output does not exist: X", None), "PresentMon output does not exist: X")

    def test_a_report_gains_the_detail_in_a_copy_that_keeps_every_other_property_in_order(self) -> None:
        got = self.call(
            "$report = [pscustomobject]@{ status = 'PRESENTMON_UNAVAILABLE'; reason = 'PresentMon output does not exist: X'; chains = @(1, 2); selectedChain = $null }\n"
            "$e = [pscustomobject]@{ detected = $true; detail = 'PRESENTMON_EVENTS_LOST: 12 lost' }\n"
            "$r = Add-AttrCudaPresentMonEventsLostDetailToReport -Report $report -EventsLost $e\n"
            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ names = @($r.PSObject.Properties.Name); reason = $r.reason; status = $r.status; chains = @($r.chains); same = [object]::ReferenceEquals($r, $report); original = $report.reason }) -Compress))")
        self.assertEqual(got["names"], ["status", "reason", "chains", "selectedChain"])
        self.assertIn("PRESENTMON_EVENTS_LOST", got["reason"])
        self.assertTrue(got["reason"].startswith("PresentMon output does not exist: X"))
        self.assertEqual((got["status"], got["chains"], got["same"]), ("PRESENTMON_UNAVAILABLE", [1, 2], False))
        self.assertEqual(got["original"], "PresentMon output does not exist: X", "the input report is never mutated")

    # --- BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1: a sweep that did not leave the host clean is a typed detail on the no-CSV terminal, never a silent "output does not exist"
    def sweep_detail(self, sweep_ps: str) -> dict:
        return self.call(
            "$report = [pscustomobject]@{ status = 'PRESENTMON_UNAVAILABLE'; reason = 'PresentMon output does not exist: X'; chains = @() }\n"
            f"$s = {sweep_ps}\n"
            "$r = Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep $s\n"
            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ names = @($r.PSObject.Properties.Name); reason = $r.reason; same = [object]::ReferenceEquals($r, $report); original = $report.reason }) -Compress))")

    def test_a_skipped_sweep_is_a_typed_detail_on_the_reason(self) -> None:
        got = self.sweep_detail("[ordered]@{ ran = $false; skippedReason = 'presentmon_process_alive'; livePresentMonProcessIds = @(43684); remaining = @(); deferred = @() }")
        self.assertEqual(got["reason"], "PresentMon output does not exist: X [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=presentmon_process_alive livePids=43684]")
        self.assertEqual((got["names"], got["same"], got["original"]), (["status", "reason", "chains"], False, "PresentMon output does not exist: X"))

    def test_a_left_session_is_named_in_the_detail(self) -> None:
        got = self.sweep_detail("[ordered]@{ ran = $true; skippedReason = $null; abortedReason = 'presentmon_process_started_during_sweep'; remaining = @('MLVAttr3-b'); deferred = @('PresentMon'); livePresentMonProcessIds = @(7001) }")
        self.assertIn("PRESENTMON_ORPHAN_SWEEP_INCOMPLETE:", got["reason"])
        for part in ("aborted=presentmon_process_started_during_sweep", "remaining=MLVAttr3-b", "deferred=PresentMon", "livePids=7001"):
            self.assertIn(part, got["reason"])

    def test_a2_a_session_that_appeared_after_the_scan_is_named_in_the_detail(self) -> None:
        # adversary A2: nothing skipped, aborted, remaining or deferred, but the final listing holds a session the first did not -- the host was never verified clean
        got = self.sweep_detail("[ordered]@{ ran = $true; skippedReason = $null; abortedReason = $null; remaining = @(); deferred = @(); newlyListed = @('MLVAttr3-other-killed-job'); listError = $null; error = $null; livePresentMonProcessIds = @(7001) }")
        self.assertEqual(got["reason"], "PresentMon output does not exist: X [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: newlyListed=MLVAttr3-other-killed-job livePids=7001]")

    def test_a_sweep_that_left_the_host_clean_adds_nothing(self) -> None:
        for sweep in ("[ordered]@{ ran = $true; skippedReason = $null; abortedReason = $null; remaining = @(); deferred = @(); listError = $null; error = $null }", "$null"):
            got = self.sweep_detail(sweep)
            self.assertTrue(got["same"], sweep)
            self.assertEqual(got["reason"], "PresentMon output does not exist: X")

    def test_a_reason_that_already_carries_the_token_is_never_given_it_twice(self) -> None:
        got = self.call(
            "$report = [pscustomobject]@{ status = 'PRESENTMON_UNAVAILABLE'; reason = 'x [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=a]' }\n"
            "$r = Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep ([ordered]@{ ran = $false; skippedReason = 'b' })\n"
            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ same = [object]::ReferenceEquals($r, $report) }) -Compress))")
        self.assertTrue(got["same"])

    def test_a_report_with_nothing_to_add_comes_back_as_the_same_object(self) -> None:
        got = self.call(
            "$report = [pscustomobject]@{ status = 'DISPLAY_ASLEEP'; reason = 'r' }\n"
            "$e = [pscustomobject]@{ detected = $false; detail = $null }\n"
            "$r = Add-AttrCudaPresentMonEventsLostDetailToReport -Report $report -EventsLost $e\n"
            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ same = [object]::ReferenceEquals($r, $report) }) -Compress))")
        self.assertTrue(got["same"])

    # --- r3 (sol B1 on 2519ce4f, report-copy-shape): both report helpers accept [object]; a dictionary report used to lose status and chains (PSObject.Properties of a dictionary are its
    # own members, not its keys). Every accepted shape now comes back as the same pscustomobject: the report's fields, only `reason` changed.
    SHAPES = {"pscustomobject": "[pscustomobject]@{ status = 'PRESENTMON_UNAVAILABLE'; reason = 'r'; chains = @(1, 2) }",
              "ordered": "[ordered]@{ status = 'PRESENTMON_UNAVAILABLE'; reason = 'r'; chains = @(1, 2) }",
              "hashtable": "@{ status = 'PRESENTMON_UNAVAILABLE'; reason = 'r'; chains = @(1, 2) }"}
    HELPERS = {"sweep": "Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep @{ skippedReason = 'presentmon_process_alive' }",
               "events": "Add-AttrCudaPresentMonEventsLostDetailToReport -Report $report -EventsLost ([pscustomobject]@{ detected = $true; detail = 'PRESENTMON_EVENTS_LOST: 12 lost' })"}

    def shaped(self, shape: str, helper: str, module_text: str | None = None) -> dict:
        return self.call(f"$report = {self.SHAPES[shape]}\n$r = {self.HELPERS[helper]}\n"
                         "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ type = $r.GetType().Name; names = @(@($r.PSObject.Properties.Name) | Sort-Object); "
                         "status = $r.status; reason = $r.reason; chains = @($r.chains); original = $report.reason }) -Compress))", module_text)

    def test_r3_b1_every_report_shape_keeps_its_fields_and_changes_only_the_reason(self) -> None:
        for helper in self.HELPERS:
            outputs = {shape: self.shaped(shape, helper) for shape in self.SHAPES}
            for shape, got in outputs.items():
                self.assertEqual((got["type"], got["names"], got["status"], got["chains"]), ("PSCustomObject", ["chains", "reason", "status"], "PRESENTMON_UNAVAILABLE", [1, 2]), (helper, shape))
                self.assertTrue(got["reason"].startswith("r ["), (helper, shape, got["reason"]))
                self.assertEqual(got["original"], "r", "the input report is never mutated")
            self.assertEqual(outputs["ordered"], outputs["pscustomobject"], helper)
            self.assertEqual(outputs["hashtable"], outputs["pscustomobject"], helper)

    def test_r3_b1_an_ordered_report_keeps_its_key_order(self) -> None:
        got = self.call("$report = [ordered]@{ status = 'S'; reason = 'r'; chains = @(); selectedChain = $null }\n"
                        "$r = Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep @{ skippedReason = 'x' }\n"
                        "Write-Output ('JSON=' + (ConvertTo-Json -InputObject @($r.PSObject.Properties.Name) -Compress))")
        self.assertEqual(got, ["status", "reason", "chains", "selectedChain"])

    def test_r3_a3_a_dictionary_report_with_a_keys_entry_keeps_every_field(self) -> None:
        # adversary A3 on 3ae8ebb2: `$Report.Keys` on a dictionary holding a 'Keys' entry reads that entry, so chains (and Keys itself) were dropped; PSBase.Keys is the real key collection
        for helper in self.HELPERS:
            got = self.call("$report = [ordered]@{ status = 'PRESENTMON_UNAVAILABLE'; reason = 'r'; chains = @(1, 2); Keys = 'status' }\n"
                            f"$r = {self.HELPERS[helper]}\n"
                            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ names = @($r.PSObject.Properties.Name); chains = @($r.chains); keys = $r.Keys }) -Compress))")
            self.assertEqual((got["names"], got["chains"], got["keys"]), (["status", "reason", "chains", "Keys"], [1, 2], "status"), helper)

    def test_r3_a2_a_path_that_contains_the_token_name_still_gets_the_detail(self) -> None:
        # adversary A2 on 3ae8ebb2: the already-annotated check matched any substring, so a CSV path under a folder named like the token suppressed the whole detail
        got = self.call("$report = [pscustomobject]@{ status = 'PRESENTMON_UNAVAILABLE'; reason = 'PresentMon output does not exist: C:\\mlvtmp\\PRESENTMON_ORPHAN_SWEEP_INCOMPLETE\\run\\presentmon.csv' }\n"
                        "$r = Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep @{ ran = $false; skippedReason = 'presentmon_process_alive'; livePresentMonProcessIds = @(6100) }\n"
                        "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ reason = $r.reason }) -Compress))")
        self.assertTrue(got["reason"].endswith("[PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=presentmon_process_alive livePids=6100]"), got["reason"])

    def test_r3_a2_a_bare_detail_reason_is_still_never_annotated_twice(self) -> None:
        got = self.call("$report = [pscustomobject]@{ reason = 'PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=a' }\n"
                        "$r = Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep @{ ran = $false; skippedReason = 'b' }\n"
                        "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ same = [object]::ReferenceEquals($r, $report) }) -Compress))")
        self.assertTrue(got["same"])

    # --- r5 (sol B2 on 2c226cd8, case-distinct-report-keys): an accepted Ordinal dictionary with status='S' and Status='OTHER' was copied into a case-insensitive table: one key was lost
    # and the output's status read OTHER. Every entry is kept now (an exact-key ordered dictionary), the status unchanged, only `reason` set -- in BOTH sibling helpers.
    def test_r5_b2_case_distinct_report_keys_are_kept_by_both_helpers(self) -> None:
        for helper in self.HELPERS:
            got = self.call("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                            "$report.Add('status', 'S'); $report.Add('Status', 'OTHER'); $report.Add('reason', 'r'); $report.Add('chains', @(1, 2))\n"
                            f"$r = {self.HELPERS[helper]}\n"
                            "$isDictionary = $r -is [System.Collections.IDictionary]\n"
                            "$names = if ($isDictionary) { @($r.PSBase.Keys) } else { @($r.PSObject.Properties.Name) }\n"
                            "$status = if ($isDictionary) { $r['status'] } else { $r.status }\n"
                            "$upper = if ($isDictionary) { $r['Status'] } else { $null }\n"
                            "$reason = if ($isDictionary) { $r['reason'] } else { $r.reason }\n"
                            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ names = @($names); status = $status; upper = $upper; reason = $reason; original = $report['reason'] }) -Compress))")
            self.assertEqual(got["names"], ["status", "Status", "reason", "chains"], helper)
            self.assertEqual((got["status"], got["upper"], got["original"]), ("S", "OTHER", "r"), helper)
            self.assertTrue(got["reason"].startswith("r ["), (helper, got["reason"]))

    def test_r5_a1_keys_that_merge_only_in_upper_case_are_kept_by_both_helpers(self) -> None:
        # r5 adversary A1 on c1186f3e: U+03A3 and U+03C2 differ in lower case, so a lower-case fold saw no collision, but the case-insensitive copy merged them and FIRST was lost
        for helper in self.HELPERS:
            got = self.call("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                            "$report.Add('status', 'S'); $report.Add('reason', 'r'); $report.Add([string][char]0x03A3, 'FIRST'); $report.Add([string][char]0x03C2, 'SECOND')\n"
                            f"$r = {self.HELPERS[helper]}\n"
                            "$isDictionary = $r -is [System.Collections.IDictionary]\n"
                            "$values = if ($isDictionary) { @($r.PSBase.Values) } else { @($r.PSObject.Properties.Value) }\n"
                            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ count = @($values).Count; values = @($values | ForEach-Object { [string]$_ } | Where-Object { $_ -in @('S', 'FIRST', 'SECOND') }) }) -Compress))")
            self.assertEqual((got["count"], got["values"]), (4, ["S", "FIRST", "SECOND"]), helper)

    # --- r5 (sol B3 on 2c226cd8, generic-sweep-record): IDictionary.Contains(string) on a Dictionary[string,object] threw, and the silent catch returned the bare report: the typed
    # PRESENTMON_ORPHAN_SWEEP_INCOMPLETE detail was lost. A generic record is read now; a record that cannot be read at all is named in the detail, never dropped.
    def test_r5_b3_a_generic_dictionary_sweep_record_keeps_the_detail(self) -> None:
        got = self.sweep_detail("[System.Collections.Generic.Dictionary[string,object]]::new(); $s.Add('skippedReason', 'capture_owner_unidentified')")
        self.assertEqual(got["reason"], "PresentMon output does not exist: X [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=capture_owner_unidentified]")

    def test_r5_b3_a_sweep_record_that_cannot_be_read_keeps_a_typed_detail(self) -> None:
        # a dictionary whose lookup throws (a ScriptProperty that throws reads as $null in PowerShell, so it cannot model this)
        got = self.sweep_detail("$(Add-Type -TypeDefinition 'public class MlvThrowingRecord : System.Collections.Hashtable { public override bool ContainsKey(object key) "
                                "{ throw new System.UnauthorizedAccessException(\"record-read-denied\"); } }'; [MlvThrowingRecord]::new())")
        self.assertTrue(got["reason"].startswith("PresentMon output does not exist: X [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: recordUnreadable="), got["reason"])
        self.assertIn("record-read-denied", got["reason"])

    # --- r6 (adversary A1 / A2 on c1521d3c): both report helpers, every dictionary report kept whole and its own reason read.
    ENTRIES = ("$isDictionary = $r -is [System.Collections.IDictionary]\n"
               "$entries = if ($isDictionary) { $v = @($r.PSBase.Values); $k = @($r.PSBase.Keys); @(for ($i = 0; $i -lt $k.Count; $i++) { \"$($k[$i].GetType().Name):$($k[$i])=$($v[$i])\" }) }"
               " else { @($r.PSObject.Properties | ForEach-Object { \"String:$($_.Name)=$($_.Value)\" }) }\n"
               "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ entries = @($entries); same = [object]::ReferenceEquals($r, $report) }) -Compress))")
    APPENDED = {"sweep": "missing [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=presentmon_process_alive]", "events": "missing [PRESENTMON_EVENTS_LOST: 12 lost]"}

    def test_r6_a1_a_report_with_an_empty_key_keeps_every_entry_in_both_helpers(self) -> None:
        # A1: the probe's [pscustomobject] conversion threw on the empty name before the exact-key path was chosen (ordered and hashtable reports alike)
        for shape in ("[ordered]@{ reason = 'missing'; status = 'PRESENTMON_UNAVAILABLE'; '' = 'keep' }", "@{ reason = 'missing'; status = 'PRESENTMON_UNAVAILABLE'; '' = 'keep' }"):
            for helper in self.HELPERS:
                with self.subTest(shape=shape[:2], helper=helper):
                    got = self.call(f"$report = {shape}\n$r = {self.HELPERS[helper]}\n" + self.ENTRIES)
                    self.assertEqual(sorted(got["entries"]), sorted([f"String:reason={self.APPENDED[helper]}", "String:status=PRESENTMON_UNAVAILABLE", "String:=keep"]))

    def test_r6_a2_a_non_string_key_dictionary_reports_own_reason_is_read_by_both_helpers(self) -> None:
        # A2: `$Report.reason` on a Dictionary[object,object] is no member (strict mode throws; without it the reason read empty and the original was lost)
        report = ("$report = [System.Collections.Generic.Dictionary[object,object]]::new(); $report.Add('reason', 'missing'); $report.Add('status', 'PRESENTMON_UNAVAILABLE');"
                  " $report.Add(1, 'keep')\n")
        # r11 (report helper contract): a non-string key that collides with no other is copied under its string form
        for helper in self.HELPERS:
            with self.subTest(helper=helper):
                got = self.call(f"{report}$r = {self.HELPERS[helper]}\n" + self.ENTRIES)
                self.assertEqual(got["entries"], [f"String:reason={self.APPENDED[helper]}", "String:status=PRESENTMON_UNAVAILABLE", "String:1=keep"])
        # the sweep detail goes after an events-lost detail the reason already carries, and the events helper sees its own exact detail and adds nothing (r11: to a NEW canonical
        # report -- a dictionary is never returned by reference once a helper has a detail to write)
        report = report.replace("'missing'", "'missing [PRESENTMON_EVENTS_LOST: 12 lost]'")
        got = self.call(f"{report}$r = {self.HELPERS['sweep']}\n" + self.ENTRIES)
        self.assertEqual(got["entries"][0], "String:reason=missing [PRESENTMON_EVENTS_LOST: 12 lost] [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=presentmon_process_alive]")
        got = self.call(f"{report}$r = {self.HELPERS['events']}\n" + self.ENTRIES)
        self.assertEqual(got["entries"], ["String:reason=missing [PRESENTMON_EVENTS_LOST: 12 lost]", "String:status=PRESENTMON_UNAVAILABLE", "String:1=keep"], got)
        self.assertFalse(got["same"], got)

    def test_r6_a1b_the_exact_key_copy_updates_the_reason_key_the_report_holds(self) -> None:
        # adversary A1 on ce87d0f8: a case-insensitive report holding `Reason` (and a key that forces the exact-key copy) came back with Reason unchanged and a new `reason` added
        for helper in self.HELPERS:
            with self.subTest(helper=helper):
                got = self.call(f"$report = [ordered]@{{ Reason = 'missing'; status = 'PRESENTMON_UNAVAILABLE'; '' = 'keep' }}\n$r = {self.HELPERS[helper]}\n" + self.ENTRIES)
                # r11: the reason-like entry is folded into the one key `reason`, in its place
                self.assertEqual(got["entries"], [f"String:reason={self.APPENDED[helper]}", "String:status=PRESENTMON_UNAVAILABLE", "String:=keep"])
        # r10 (sol B1): an ordinal report whose own comparer calls no key `reason` but which holds `Reason` has its reason there: the detail is appended to that text, never added beside it
        got = self.call("$report = [System.Collections.Generic.Dictionary[object,object]]::new(); $report.Add('Reason', 'other'); $report.Add(1, 'keep')\n"
                        f"$r = {self.HELPERS['sweep']}\n" + self.ENTRIES)
        self.assertEqual(got["entries"], ["String:reason=other [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=presentmon_process_alive]", "String:1=keep"])

    # --- r7 (r6 adversary A2 / A3 on 836a3d61, Dot 54d909b1): the reason key is chosen by ordinal comparison and the report's own comparer, never by PowerShell's culture-sensitive
    # -eq (which ignores U+00AD, U+200B and U+0000), and a copy never lets an added `reason` overwrite a distinct entry. Ignorable characters are tagged before the JSON leaves pwsh.
    TAGGED = ENTRIES.replace("entries = @($entries)", "entries = @($entries | ForEach-Object { $_.Replace([string][char]0xAD, '<AD>').Replace([string][char]0x200B, '<200B>').Replace([string][char]0, '<0>') })")
    ADDED = {"sweep": "PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=presentmon_process_alive", "events": "PRESENTMON_EVENTS_LOST: 12 lost"}

    def test_r7_a2_the_exact_key_copy_updates_the_key_the_comparer_matches_never_an_ignorable_lookalike(self) -> None:
        for char, tag in (("0xAD", "<AD>"), ("0x200B", "<200B>"), ("0", "<0>")):
            for helper in self.HELPERS:
                with self.subTest(char=tag, helper=helper):
                    got = self.call("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::OrdinalIgnoreCase)\n"
                                    f"$report.Add('rea' + [char]{char} + 'son', 'OTHER'); $report.Add('Reason', 'missing'); $report.Add('', 'keep')\n"
                                    f"$r = {self.HELPERS[helper]}\n" + self.TAGGED)
                    self.assertEqual(got["entries"], [f"String:rea{tag}son=OTHER", f"String:reason={self.APPENDED[helper]}", "String:=keep"])

    def test_r7_a3_an_added_reason_never_overwrites_a_distinct_reason_entry(self) -> None:
        # r10 (sol B1): the distinct `Reason` is never overwritten -- and no `reason` is added beside it either: its text carries the detail (r11: folded into the one key `reason`)
        for helper in self.HELPERS:
            with self.subTest(helper=helper):
                got = self.call("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                                f"$report.Add('Reason', 'original'); $report.Add('status', 'S')\n$r = {self.HELPERS[helper]}\n" + self.ENTRIES)
                self.assertEqual(got["entries"], [f"String:reason=original [{self.ADDED[helper]}]", "String:status=S"])

    def test_r7_the_original_reason_survives_whatever_comparer_the_report_uses(self) -> None:
        # the report's own comparer names the reason entry: it carries the detail, never duplicated, under Ordinal, OrdinalIgnoreCase and InvariantCultureIgnoreCase (r11: in the one
        # canonical key `reason`, whatever the input spelling)
        cases = {"Ordinal": ("reason", "[StringComparer]::Ordinal"), "OrdinalIgnoreCase": ("Reason", "[StringComparer]::OrdinalIgnoreCase"),
                 "InvariantCultureIgnoreCase": ("REA<AD>SON", "[StringComparer]::InvariantCultureIgnoreCase")}
        for name, (key, comparer) in cases.items():
            for helper in self.HELPERS:
                with self.subTest(comparer=name, helper=helper):
                    ps_key = key.replace("<AD>", "' + [char]0xAD + '")
                    got = self.call(f"$report = [System.Collections.Generic.Dictionary[string,object]]::new({comparer})\n"
                                    f"$report.Add('{ps_key}', 'missing'); $report.Add('status', 'S')\n$r = {self.HELPERS[helper]}\n" + self.TAGGED)
                    self.assertEqual(sorted(got["entries"]), sorted([f"String:reason={self.APPENDED[helper]}", "String:status=S"]))

    def test_r7_b_a2_the_comparer_names_the_reason_key_when_its_text_is_ambiguous(self) -> None:
        # adversary A2 on 0805902c: `status` holds the same text as the culture-matched `rea<U+00AD>son`, so the value step was ambiguous and the OrdinalIgnoreCase step found nothing:
        # a fourth entry was added. The report's own comparer names the key now (Dictionary's Comparer, and SortedDictionary's IComparer)
        for kind, ctor in (("Dictionary", "[System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::InvariantCultureIgnoreCase)"),
                           ("SortedDictionary", "[System.Collections.Generic.SortedDictionary[string,object]]::new([StringComparer]::InvariantCultureIgnoreCase)")):
            for helper in self.HELPERS:
                with self.subTest(kind=kind, helper=helper):
                    got = self.call(f"$report = {ctor}\n$report.Add('rea' + [char]0xAD + 'son', 'missing'); $report.Add('status', 'missing'); $report.Add('', 'keep')\n"
                                    f"$r = {self.HELPERS[helper]}\n" + self.TAGGED)
                    self.assertEqual(sorted(got["entries"]), sorted([f"String:reason={self.APPENDED[helper]}", "String:status=missing", "String:=keep"]))

    def test_r8_a2_an_unreadable_comparer_with_an_ambiguous_reason_key_leaves_the_report_unchanged(self) -> None:
        # r7 adversary A2 on 6d30ac14: a Hashtable / OrderedDictionary built with InvariantCultureIgnoreCase exposes no comparer; `status` holds the same text as the culture-matched
        # `rea<U+00AD>son`, so no step names the key, and the copy added a fourth entry (`reason`) beside the untouched one. Fail closed: the same report, every entry as it was
        for kind, ctor in (("Hashtable", "[System.Collections.Hashtable]::new([StringComparer]::InvariantCultureIgnoreCase)"),
                           ("OrderedDictionary", "[System.Collections.Specialized.OrderedDictionary]::new([StringComparer]::InvariantCultureIgnoreCase)")):
            for helper in self.HELPERS:
                with self.subTest(kind=kind, helper=helper):
                    got = self.call(f"$report = {ctor}\n$report.Add('rea' + [char]0xAD + 'son', 'missing'); $report.Add('status', 'missing'); $report.Add('', 'keep')\n"
                                    f"$r = {self.HELPERS[helper]}\n" + self.TAGGED)
                    self.assertEqual(sorted(got["entries"]), sorted(["String:rea<AD>son=missing", "String:status=missing", "String:=keep"]))
                    self.assertTrue(got["same"], "the report itself comes back")
        # control: the same unreadable comparer with ONE holder of the text still names that key (r11: folded into the one key `reason`, in its place)
        for helper in self.HELPERS:
            with self.subTest(control=helper):
                got = self.call("$report = [System.Collections.Specialized.OrderedDictionary]::new([StringComparer]::InvariantCultureIgnoreCase)\n"
                                f"$report.Add('rea' + [char]0xAD + 'son', 'missing'); $report.Add('status', 'S'); $report.Add('', 'keep')\n$r = {self.HELPERS[helper]}\n" + self.TAGGED)
                self.assertEqual(got["entries"], [f"String:reason={self.APPENDED[helper]}", "String:status=S", "String:=keep"])

    # --- r10 (sol B1 on bca900cb, report-helper-composition): the exact-key copy of a case-insensitive report (an [ordered] `Reason` plus a key a pscustomobject cannot carry) is a
    # case-sensitive dictionary, so the NEXT helper call asked it for `reason`, found nothing, and added a `reason` beside `Reason`: the original text and the earlier diagnostic stayed
    # stranded under `Reason`. A later call finds the reason entry under the key it already has (any casing), appends to that one entry, and adds no second reason-like key.
    EV_TEXT = "PRESENTMON_EVENTS_LOST: 12 lost"
    SW_TEXT = "PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=capture_owner_unidentified"
    STEPS = {"events": "$r = Add-AttrCudaPresentMonEventsLostDetailToReport -Report $r -EventsLost $e",
             "sweep": "$r = Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $r -Sweep @{ skippedReason = 'capture_owner_unidentified' }"}
    COMPOSED = ENTRIES.replace("same = ", "dotReason = $dot; same = ")
    EVENTS_RECORD = "$e = [pscustomobject]@{ detected = $true; detail = 'PRESENTMON_EVENTS_LOST: 12 lost' }\n"
    DOT_REASON = "\n$dot = try { [string]$r.reason } catch { '<throws>' }\n"

    def compose_on(self, report_statement: str, *steps: str) -> dict:
        return self.call(report_statement + "\n" + self.EVENTS_RECORD + "$r = $report\n" + "\n".join(self.STEPS[step] for step in steps) + self.DOT_REASON + self.COMPOSED)

    def compose(self, report_ps: str, *steps: str) -> dict:
        return self.compose_on("$report = " + report_ps, *steps)

    @staticmethod
    def reason_like(entries: list[str]) -> list[str]:
        return [e for e in entries if e.split(":", 1)[1].split("=", 1)[0].lower() == "reason"]

    def test_r10_b1_sols_repro_events_then_sweep_keeps_one_accumulated_reason(self) -> None:
        for name, report in (("empty-key", "[ordered]@{ Reason = 'r'; status = 'S'; '' = 'keep' }"), ("integer-key", "[ordered]@{ Reason = 'r'; 1 = 'keep' }")):
            with self.subTest(report=name):
                got = self.compose(report, "events", "sweep")
                accumulated = f"r [{self.EV_TEXT}] [{self.SW_TEXT}]"
                self.assertEqual(self.reason_like(got["entries"]), [f"String:reason={accumulated}"], got)
                self.assertEqual(len(got["entries"]), 3 if name == "empty-key" else 2, got)
                self.assertEqual(got["dotReason"], accumulated, "`.reason` still reads the accumulated text (the copy keeps the report's case-insensitive lookup)")

    def test_r10_b1_either_helper_applied_twice_changes_nothing_the_second_time(self) -> None:
        for step in self.STEPS:
            for name, report in (("empty-key", "[ordered]@{ Reason = 'r'; status = 'S'; '' = 'keep' }"), ("integer-key", "[ordered]@{ Reason = 'r'; 1 = 'keep' }"),
                                 ("hashtable", "@{ Reason = 'r'; status = 'S'; '' = 'keep' }")):
                with self.subTest(step=step, report=name):
                    once = self.compose(report, step)
                    twice = self.compose(report, step, step)
                    self.assertEqual(len(self.reason_like(once["entries"])), 1, once)
                    self.assertEqual(sorted(twice["entries"]), sorted(once["entries"]), twice)

    def test_r10_b1_the_helpers_compose_in_either_order_without_losing_text(self) -> None:
        for first, second in (("events", "sweep"), ("sweep", "events"), ("sweep", "sweep"), ("events", "events")):
            with self.subTest(first=first, second=second):
                got = self.compose("[ordered]@{ Reason = 'r'; status = 'S'; '' = 'keep' }", first, second)
                (entry,) = self.reason_like(got["entries"])
                for step in {first, second}:
                    self.assertIn(self.EV_TEXT if step == "events" else self.SW_TEXT, entry)
                self.assertTrue(entry.startswith("String:reason=r ["), entry)
                self.assertEqual(got["dotReason"], entry[len("String:reason="):], got)

    def test_r10_b1_a_case_sensitive_dictionary_holding_reason_and_Reason_keeps_both_texts(self) -> None:
        # r11 rule: every reason-like entry's text in enumeration order (an exact repeat left out) folds into the one key `reason`, at the place of the first; no text is lost and no
        # second reason-like key remains, across a second helper call too
        ctor = ("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                "$report.Add('Reason', 'first'); $report.Add('status', 'S'); $report.Add('reason', 'second')")
        for step in self.STEPS:
            with self.subTest(step=step):
                got = self.compose_on(ctor, step)
                added = self.EV_TEXT if step == "events" else self.SW_TEXT
                self.assertEqual(got["entries"], [f"String:reason=first second [{added}]", "String:status=S"], got)
                self.assertEqual(got["dotReason"], f"first second [{added}]", got)
        got = self.compose_on(ctor, "events", "sweep")
        self.assertEqual(got["entries"], [f"String:reason=first second [{self.EV_TEXT}] [{self.SW_TEXT}]", "String:status=S"], got)
        self.assertEqual(got["dotReason"], f"first second [{self.EV_TEXT}] [{self.SW_TEXT}]", got)

    def test_r10_b1_two_case_variants_with_no_exact_reason_write_to_the_first_and_keep_both(self) -> None:
        # r11 (sol r10 B2 b): the two texts fold into the one key `reason`, and `.reason` (the dotted read) returns them -- it read '' before
        ctor = ("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                "$report.Add('Reason', 'first'); $report.Add('REASON', 'second')")
        for step in self.STEPS:
            with self.subTest(step=step):
                got = self.compose_on(ctor, step)
                added = self.EV_TEXT if step == "events" else self.SW_TEXT
                self.assertEqual(got["entries"], [f"String:reason=first second [{added}]"], got)
                self.assertEqual(got["dotReason"], f"first second [{added}]", got)

    def test_r10_b1_controls_a_lowercase_reason_and_an_ordinary_report_compose_as_before(self) -> None:
        accumulated = f"r [{self.EV_TEXT}] [{self.SW_TEXT}]"
        got = self.compose("[ordered]@{ reason = 'r'; status = 'S'; '' = 'keep' }", "events", "sweep")
        self.assertEqual(sorted(got["entries"]), sorted([f"String:reason={accumulated}", "String:status=S", "String:=keep"]), got)
        for report in ("[pscustomobject]@{ status = 'S'; reason = 'r' }", "[ordered]@{ status = 'S'; reason = 'r' }", "@{ status = 'S'; reason = 'r' }"):
            with self.subTest(report=report[:16]):
                got = self.compose(report, "events", "sweep")
                self.assertEqual(sorted(got["entries"]), sorted([f"String:reason={accumulated}", "String:status=S"]), got)
                self.assertEqual(got["dotReason"], accumulated)

    def test_r10_b1_a_report_with_no_reason_still_gains_exactly_one(self) -> None:
        got = self.compose("[ordered]@{ status = 'S'; '' = 'keep' }", "events", "sweep")
        self.assertEqual(self.reason_like(got["entries"]), [f"String:reason={self.EV_TEXT} [{self.SW_TEXT}]"], got)

    # --- r11 (sol r10 B1/B2 on 218fceaa, fable key3 REPORT-HELPER-ACCUMULATION-EXACT-DEDUPE-1; hub convergence ruling): the report helper contract (r11). A dictionary report comes
    # back as a NEW canonical report whose one key `reason` holds every reason-like text (exact-equality dedupe) plus the diagnostic once; `.reason` (the dotted read) is asserted on
    # every row. Catalogue rows: report-helper-preannotated-holder, report-helper-culture-composition, report-helper-uppercase-dot-reason.
    PREANNOTATED = {"sweep": "Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep @{ skippedReason = 'capture_owner_unidentified' }",
                    "events": "Add-AttrCudaPresentMonEventsLostDetailToReport -Report $report -EventsLost ([pscustomobject]@{ detected = $true; detail = 'PRESENTMON_EVENTS_LOST: 12 lost' })"}

    def test_r11_b1_sols_preannotated_holder_keeps_every_text_and_the_diagnostic(self) -> None:
        # sol r10 B1: another reason-like entry already holding a diagnostic made both helpers return the input dictionary with `.reason` = 'first'
        holders = {"sweep": ("second [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=x]", f"first second [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=x] [{self.SW_TEXT}]"),
                   "events": (f"second [{self.EV_TEXT}]", f"first second [{self.EV_TEXT}]")}
        for helper, (holder, expected) in holders.items():
            with self.subTest(helper=helper):
                got = self.call("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                                f"$report.Add('reason', 'first'); $report.Add('Reason', '{holder}')\n$r = {self.PREANNOTATED[helper]}" + self.DOT_REASON + self.COMPOSED)
                self.assertEqual(got["entries"], [f"String:reason={expected}"], got)
                self.assertEqual(got["dotReason"], expected, got)
                self.assertFalse(got["same"], "a dictionary is never returned by reference once the helper has a detail to write")

    def test_r11_b2a_a_culture_comparer_lookalike_composes_in_either_order(self) -> None:
        # sol r10 B2 (a): the first helper left the lookalike key in the copy, so the second added `reason` beside it and stranded the first diagnostic
        ctor = ("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::InvariantCultureIgnoreCase)\n"
                "$report.Add('rea' + [char]0xAD + 'son', 'r'); $report.Add('status', 'S'); $report.Add('', 'keep')")
        for first, second in (("events", "sweep"), ("sweep", "events")):
            with self.subTest(first=first, second=second):
                got = self.compose_on(ctor, first, second)
                texts = {"events": self.EV_TEXT, "sweep": self.SW_TEXT}
                expected = f"r [{texts[first]}] [{texts[second]}]"
                self.assertEqual(got["entries"], [f"String:reason={expected}", "String:status=S", "String:=keep"], got)
                self.assertEqual(got["dotReason"], expected, got)

    def test_r11_b2b_two_uppercase_variants_read_through_the_dotted_reason_in_either_order(self) -> None:
        # sol r10 B2 (b): an ordinal Reason='first' and REASON='second' returned `.reason` = '' in both composition orders
        ctor = ("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                "$report.Add('Reason', 'first'); $report.Add('REASON', 'second')")
        for first, second in (("events", "sweep"), ("sweep", "events")):
            with self.subTest(first=first, second=second):
                got = self.compose_on(ctor, first, second)
                texts = {"events": self.EV_TEXT, "sweep": self.SW_TEXT}
                expected = f"first second [{texts[first]}] [{texts[second]}]"
                self.assertEqual(self.reason_like(got["entries"]), [f"String:reason={expected}"], got)
                self.assertEqual(got["dotReason"], expected, got)

    def test_r11_fable_the_accumulated_reason_dedupes_on_exact_equality_never_containment(self) -> None:
        # fable key3: PRESENTMON_UNAVAILABLE and 'PRESENTMON_UNAVAILABLE: no rows' read as one under substring containment, and the shorter text was lost
        for helper in self.HELPERS:
            with self.subTest(helper=helper):
                got = self.call("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                                "$report.Add('reason', 'PRESENTMON_UNAVAILABLE'); $report.Add('Reason', 'PRESENTMON_UNAVAILABLE: no rows'); $report.Add('REASON', 'PRESENTMON_UNAVAILABLE')\n"
                                f"$r = {self.HELPERS[helper]}" + self.DOT_REASON + self.COMPOSED)
                expected = f"PRESENTMON_UNAVAILABLE PRESENTMON_UNAVAILABLE: no rows [{self.ADDED[helper]}]"
                self.assertEqual(got["entries"], [f"String:reason={expected}"], got)
                self.assertEqual(got["dotReason"], expected, got)

    def test_r11_a_dictionary_report_is_a_new_object_and_the_input_is_never_mutated(self) -> None:
        shapes = {"ordered": "$report = [ordered]@{ reason = 'r'; status = 'S' }",
                  "hashtable": "$report = @{ reason = 'r'; status = 'S' }",
                  "ordinal": "$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal); $report.Add('reason', 'r'); $report.Add('status', 'S')",
                  "culture": "$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::InvariantCultureIgnoreCase); $report.Add('reason', 'r'); $report.Add('status', 'S')",
                  "sorted": "$report = [System.Collections.Generic.SortedDictionary[string,object]]::new([StringComparer]::Ordinal); $report.Add('reason', 'r'); $report.Add('status', 'S')",
                  "object-keys": "$report = [System.Collections.Generic.Dictionary[object,object]]::new(); $report.Add('reason', 'r'); $report.Add('status', 'S')",
                  "colliding": "$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal); $report.Add('reason', 'r'); $report.Add('status', 'S'); $report.Add('Status', 'T')",
                  "empty-key": "$report = [ordered]@{ reason = 'r'; status = 'S'; '' = 'keep' }"}
        for shape, ctor in shapes.items():
            for helper in self.HELPERS:
                with self.subTest(shape=shape, helper=helper):
                    got = self.call(f"{ctor}\n$r = {self.HELPERS[helper]}" + self.DOT_REASON +
                                    "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ same = [object]::ReferenceEquals($r, $report); dotReason = $dot;"
                                    " inputReason = [string]$report['reason']; inputCount = $report.Count }) -Compress))")
                    self.assertFalse(got["same"], got)
                    self.assertEqual(got["dotReason"], f"r [{self.ADDED[helper]}]", got)
                    self.assertEqual((got["inputReason"], got["inputCount"]), ("r", {"colliding": 3, "empty-key": 3}.get(shape, 2)), "the input report is never mutated")

    def test_r11_keys_that_collide_take_the_exact_key_rule_and_keep_every_value(self) -> None:
        # the documented collision rule: no value is dropped; the report is an exact-key OrderedDictionary, the reason-like entries folded into `reason`, and a second call is stable
        cases = {"case-variants": ("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                                   "$report.Add('status', 'S'); $report.Add('Status', 'OTHER'); $report.Add('Reason', 'r')",
                                   ["String:status=S", "String:Status=OTHER", "String:reason={}"]),
                 "string-form": ("$report = [System.Collections.Generic.Dictionary[object,object]]::new()\n$report.Add('reason', 'r'); $report.Add(1, 'int'); $report.Add('1', 'str')",
                                 ["String:reason={}", "Int32:1=int", "String:1=str"])}
        for name, (ctor, entries) in cases.items():
            with self.subTest(case=name):
                got = self.compose_on(ctor, "sweep", "events", "events")
                expected = f"r [{self.SW_TEXT}] [{self.EV_TEXT}]"
                self.assertEqual(got["entries"], [e.format(expected) for e in entries], got)
                self.assertEqual(got["dotReason"], expected, got)

    def test_r11_a_non_string_key_that_collides_with_nothing_is_copied_under_its_string_form(self) -> None:
        got = self.compose("[ordered]@{ Reason = 'r'; 7 = 'seven'; status = 'S' }", "events")
        self.assertEqual(got["entries"], [f"String:reason=r [{self.EV_TEXT}]", "String:7=seven", "String:status=S"], got)
        self.assertEqual(got["dotReason"], f"r [{self.EV_TEXT}]", got)

    # --- r13 (sol r12 B1 on d32a71f0; opus key3 / fable r12 REPORT-HELPER-TYPED-KEY-DICTIONARY-THROW-1): a dictionary whose key type cannot be a string and that shows no public Comparer
    # (ReadOnlyDictionary[int,object], ImmutableDictionary[int,object], ImmutableSortedDictionary[int,object]) holds no `reason` by definition. The one-holder rule asked it
    # `ContainsKey('reason')`, which bound to ContainsKey(int) and threw outside any try. It now takes the r11 canonical-report route like every other dictionary.
    TYPED_KEY_SHAPES = {
        "readonly-int": "$d = [System.Collections.Generic.Dictionary[int,object]]::new(); $d.Add(7, 'keep'); $report = [System.Collections.ObjectModel.ReadOnlyDictionary[int,object]]::new($d)",
        "immutable-int": "$report = [System.Collections.Immutable.ImmutableDictionary[int,object]]::Empty.Add(7, 'keep')",
        "immutable-sorted-int": "$report = [System.Collections.Immutable.ImmutableSortedDictionary[int,object]]::Empty.Add(7, 'keep')",
        "readonly-guid": "$d = [System.Collections.Generic.Dictionary[guid,object]]::new(); $d.Add([guid]'00000000-0000-0000-0000-000000000007', 'keep'); $report = [System.Collections.ObjectModel.ReadOnlyDictionary[guid,object]]::new($d)",
        # controls that already worked: a public Comparer answers (Dictionary, SortedDictionary, ConcurrentDictionary), or the key type admits a string (object-keyed read-only map)
        "control-dictionary-int": "$report = [System.Collections.Generic.Dictionary[int,object]]::new(); $report.Add(7, 'keep')",
        "control-sorted-int": "$report = [System.Collections.Generic.SortedDictionary[int,object]]::new(); $report.Add(7, 'keep')",
        "control-concurrent-int": "$report = [System.Collections.Concurrent.ConcurrentDictionary[int,object]]::new(); $null = $report.TryAdd(7, 'keep')",
        "control-readonly-object": "$d = [System.Collections.Generic.Dictionary[object,object]]::new(); $d.Add(7, 'keep'); $report = [System.Collections.ObjectModel.ReadOnlyDictionary[object,object]]::new($d)"}

    def test_r13_a_typed_key_dictionary_with_no_public_comparer_takes_the_canonical_report_route(self) -> None:
        for shape, ctor in self.TYPED_KEY_SHAPES.items():
            for helper in self.HELPERS:
                with self.subTest(shape=shape, helper=helper):
                    got = self.call(f"{ctor}\n$r = {self.HELPERS[helper]}" + self.DOT_REASON + self.COMPOSED)
                    # the canonical report stringifies the key: {'7'='keep'; reason=<detail>} (the Guid row under its string form)
                    expected_key = "String:00000000-0000-0000-0000-000000000007=keep" if "guid" in shape else "String:7=keep"
                    self.assertEqual(got["entries"], [expected_key, f"String:reason={self.ADDED[helper]}"], got)
                    self.assertEqual(got["dotReason"], self.ADDED[helper], got)
                    self.assertFalse(got["same"], "the input dictionary is never returned once the helper has a detail to write")

    def test_r13_a_typed_key_dictionary_composes_in_either_helper_order(self) -> None:
        for shape in ("readonly-int", "immutable-int", "immutable-sorted-int"):
            for first, second in (("events", "sweep"), ("sweep", "events")):
                with self.subTest(shape=shape, first=first, second=second):
                    got = self.compose_on(self.TYPED_KEY_SHAPES[shape], first, second)
                    texts = {"events": self.EV_TEXT, "sweep": self.SW_TEXT}
                    self.assertEqual(got["entries"][0], "String:7=keep", got)
                    self.assertEqual(self.reason_like(got["entries"]), [f"String:reason={texts[first]} [{texts[second]}]"], got)
                    self.assertEqual(got["dotReason"], f"{texts[first]} [{texts[second]}]", got)

    def test_r13_nothing_to_add_still_returns_a_typed_key_dictionary_itself(self) -> None:
        for call in ("Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep $null",
                     "Add-AttrCudaPresentMonEventsLostDetailToReport -Report $report -EventsLost $null"):
            with self.subTest(call=call[:40]):
                got = self.call(f"{self.TYPED_KEY_SHAPES['readonly-int']}\n$r = {call}\n" + self.ENTRIES)
                self.assertTrue(got["same"], got)

    def test_r13_a_report_with_string_keys_whose_reason_lookup_throws_fails_closed(self) -> None:
        # the narrowing of the r13 guard: only a report with NO string key is treated as holding no `reason` when its lookup throws; one that has string keys and cannot answer comes back unchanged
        ctor = ("class ThrowingReport : System.Collections.Specialized.OrderedDictionary { [bool] Contains([object]$key) { throw 'lookup refused' } }\n"
                "$report = [ThrowingReport]::new(); $report.Add('status', 'S'); $report.Add(7, 'keep')")
        for helper in self.HELPERS:
            with self.subTest(helper=helper):
                got = self.call(f"{ctor}\n$r = {self.HELPERS[helper]}\n" + self.ENTRIES)
                self.assertTrue(got["same"], got)
                self.assertEqual(got["entries"], ["String:status=S", "Int32:7=keep"], got)

    def test_r13_a_typed_key_sweep_record_is_unreadable_not_a_throw(self) -> None:
        # the sweep record is read inside the r5 try: a record keyed by something other than strings has no field to read and is named, never thrown (documented r5 behaviour, pinned)
        got = self.call(f"{self.TYPED_KEY_SHAPES['readonly-int']}\n$r = Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report ([ordered]@{{ reason = 'r' }}) -Sweep $report"
                        + "\n$dot = [string]$r.reason\nWrite-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ dotReason = $dot }) -Compress))")
        self.assertTrue(got["dotReason"].startswith("r [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: recordUnreadable="), got)

    def test_r11_nothing_to_add_still_returns_the_dictionary_itself(self) -> None:
        # the contract's other half: with no detail to write (a clean sweep, no events record) the helper adds nothing and returns the report it was given
        for call in ("Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep @{ remaining = @() }",
                     "Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $report -Sweep $null",
                     "Add-AttrCudaPresentMonEventsLostDetailToReport -Report $report -EventsLost ([pscustomobject]@{ detected = $false; detail = $null })",
                     "Add-AttrCudaPresentMonEventsLostDetailToReport -Report $report -EventsLost $null"):
            with self.subTest(call=call[:60]):
                got = self.call("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal); $report.Add('Reason', 'a'); $report.Add('REASON', 'b')\n"
                                f"$r = {call}\n" + self.ENTRIES)
                self.assertTrue(got["same"], got)

    def test_mutation_a_canonical_copy_without_the_other_keys_loses_a_dictionary_reports_fields_again(self) -> None:
        module = MODULE.read_text(encoding="utf-8")
        branch = "if ($canonical.Contains($name)) { $collides = $true } else { $canonical.Add($name, $valueList[$index]) }"
        self.assertEqual(module.count(branch), 2, "both report helpers carry the canonical copy of every other key")
        mutated = module.replace(branch, "$collides = $false", 2)
        for helper in self.HELPERS:
            got = self.shaped("ordered", helper, module_text=mutated)
            self.assertIsNone(got["status"], f"sol's r3 B1 repro ({helper}): status is lost")
        for helper in self.HELPERS:
            got = self.shaped("ordered", helper)
            self.assertEqual(got["status"], "PRESENTMON_UNAVAILABLE", f"control ({helper})")

    def test_mutation_containment_dedupe_loses_a_text_again(self) -> None:
        # fable key3: the exact-equality dedupe is what keeps the shorter text; a containment test drops it
        module = MODULE.read_text(encoding="utf-8")
        anchor = "foreach ($kept in $texts) { if ([string]::Equals($kept, $text, [StringComparison]::Ordinal)) { $repeat = $true } }"
        self.assertEqual(module.count(anchor), 2, "both report helpers carry the exact dedupe")
        mutated = module.replace(anchor, "foreach ($kept in $texts) { if ($kept.Contains($text) -or $text.Contains($kept)) { $repeat = $true } }", 2)
        got = self.call("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                        "$report.Add('reason', 'PRESENTMON_UNAVAILABLE: no rows'); $report.Add('Reason', 'PRESENTMON_UNAVAILABLE')\n"
                        f"$r = {self.HELPERS['sweep']}" + self.DOT_REASON + self.COMPOSED, module_text=mutated)
        self.assertEqual(got["dotReason"], f"PRESENTMON_UNAVAILABLE: no rows [{self.ADDED['sweep']}]", "the mutation drops the shorter text")
        got = self.call("$report = [System.Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)\n"
                        "$report.Add('reason', 'PRESENTMON_UNAVAILABLE: no rows'); $report.Add('Reason', 'PRESENTMON_UNAVAILABLE')\n"
                        f"$r = {self.HELPERS['sweep']}" + self.DOT_REASON + self.COMPOSED)
        self.assertEqual(got["dotReason"], f"PRESENTMON_UNAVAILABLE: no rows PRESENTMON_UNAVAILABLE [{self.ADDED['sweep']}]", "control: the real module keeps both")

    # --- the wrappers run logman as a child process under a deadline (UM-SWEEP-LOGMAN-BOUND-1); the tests hand them a stub executable
    HANGING_STUB = "Start-Sleep -Seconds 6\nexit 0\n"

    def test_the_listing_wrapper_returns_the_text_and_the_exit_code_of_logman_query(self) -> None:
        stub = write_logman_stub(self.tmp, "if ($args[0] -eq 'query' -and $args[1] -eq '-ets') { Write-Output 'PresentMon   Trace   Running' }\nexit 0\n")
        got = self.call(f"$r = Get-AttrCudaEtsSessionListing -LogmanPath '{ps(stub)}'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Compress))")
        self.assertEqual((got["exitCode"], got["error"], got["timedOut"]), (0, None, False))
        self.assertIn("PresentMon   Trace   Running", got["text"])

    def test_the_listing_wrapper_reports_a_failing_logman_without_throwing(self) -> None:
        stub = write_logman_stub(self.tmp, "Write-Output 'ERROR'\nexit 5\n")
        got = self.call(f"$r = Get-AttrCudaEtsSessionListing -LogmanPath '{ps(stub)}'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Compress))")
        self.assertEqual(got["exitCode"], 5)

    def test_the_listing_wrapper_reports_a_logman_that_cannot_run_without_throwing(self) -> None:
        got = self.call("$r = Get-AttrCudaEtsSessionListing -LogmanPath 'C:\\no-such-dir\\logman.exe'\nWrite-Output ('JSON=' + ($r | ConvertTo-Json -Compress))")
        self.assertIsNone(got["exitCode"])
        self.assertTrue(got["error"], got)

    def timed(self, call: str, module_text: str | None = None) -> dict:
        return self.call("$sw = [Diagnostics.Stopwatch]::StartNew()\n" + call + "\n$sw.Stop()\n"
                         "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ result = $r; seconds = $sw.Elapsed.TotalSeconds }) -Depth 4 -Compress))", module_text)

    def test_a_listing_that_stalls_is_cut_off_at_its_deadline(self) -> None:
        stub = write_logman_stub(self.tmp, self.HANGING_STUB)
        got = self.timed(f"$r = Get-AttrCudaEtsSessionListing -LogmanPath '{ps(stub)}' -TimeoutSeconds 1")
        self.assertTrue(got["result"]["timedOut"], got)
        self.assertIsNone(got["result"]["exitCode"])
        self.assertIn("did not exit within 1 s", got["result"]["error"])
        self.assertLess(got["seconds"], 5.0, "cut off at the deadline, not after the stall")

    def test_a_stop_that_stalls_is_cut_off_at_its_deadline(self) -> None:
        stub = write_logman_stub(self.tmp, self.HANGING_STUB)
        got = self.timed(f"$r = Stop-AttrCudaEtsSession -SessionName 'MLVAttr3-job-1' -LogmanPath '{ps(stub)}' -TimeoutSeconds 1")
        self.assertTrue(got["result"]["timedOut"], got)
        self.assertIsNone(got["result"]["exitCode"])
        self.assertLess(got["seconds"], 5.0)

    def test_mutation_without_the_deadline_a_stalled_logman_holds_the_caller(self) -> None:
        module = MODULE.read_text(encoding="utf-8")
        anchor = "$child.WaitForExit($TimeoutSeconds * 1000)"
        self.assertEqual(module.count(anchor), 1, "the mutation anchor must exist exactly once")
        stub = write_logman_stub(self.tmp, self.HANGING_STUB)
        got = self.timed(f"$r = Get-AttrCudaEtsSessionListing -LogmanPath '{ps(stub)}' -TimeoutSeconds 1", module_text=module.replace(anchor, "$child.WaitForExit(600000)", 1))
        self.assertFalse(got["result"]["timedOut"], "the mutation never times out")
        self.assertEqual(got["result"]["exitCode"], 0)
        self.assertGreater(got["seconds"], 5.0, "and holds the caller for the whole stall: the bound is what prevents it")

    def test_the_stop_wrapper_stops_only_this_harnesss_own_session_names(self) -> None:
        marker = self.tmp / "stops.log"
        stub = write_logman_stub(self.tmp, f"if ($args[0] -eq 'stop') {{ Add-Content -LiteralPath '{ps(marker)}' -Value ($args[1] + ' ' + $args[2]); exit 0 }} else {{ exit 9 }}\n")
        got = self.call(
                        "$all = foreach ($n in @('PresentMon', 'presentmon', 'MLVAttr3-job-1', 'NT Kernel Logger', 'PresentMon_other', 'MLVAttr3-', 'EventLog-System', 'x -ets; y', 'MyMLVAttr3-x')) "
                        f"{{ [ordered]@{{ name = $n; result = (Stop-AttrCudaEtsSession -SessionName $n -LogmanPath '{ps(stub)}') }} }}\n"
                        "Write-Output ('JSON=' + (ConvertTo-Json -InputObject @($all) -Depth 4 -Compress))")
        by_name = {row["name"]: row["result"] for row in got}
        for ok in ("PresentMon", "presentmon", "MLVAttr3-job-1"):
            self.assertEqual((by_name[ok]["exitCode"], by_name[ok]["error"]), (0, None), ok)
        for refused in ("NT Kernel Logger", "PresentMon_other", "MLVAttr3-", "EventLog-System", "x -ets; y", "MyMLVAttr3-x"):
            self.assertIsNone(by_name[refused]["exitCode"], refused)
            self.assertIn("refused", by_name[refused]["error"], refused)
        self.assertEqual(sorted(marker.read_text(encoding="utf-8").split("\n")[:-1]), ["MLVAttr3-job-1 -ets", "PresentMon -ets", "presentmon -ets"])

    def test_the_detail_is_never_added_twice(self) -> None:
        once = self.with_detail("r", {"detected": True})
        again = run_pwsh(["-Command", f"$ErrorActionPreference = 'Stop'\nImport-Module '{ps(MODULE)}' -Force\n"
                          f"$e = [pscustomobject]@{{ detected = $true; detail = 'PRESENTMON_EVENTS_LOST: 12 lost' }}\n"
                          f"Write-Output ('OUT=' + (Add-AttrCudaPresentMonEventsLostDetail -Reason '{once}' -EventsLost $e))"])
        self.assertEqual(next(l for l in again.stdout.splitlines() if l.startswith("OUT="))[4:], once)

    # --- BACHELOR-PRESENTMON-SWEEP-UNREACHABLE-1: the owner record writer (Write-AttrCudaPresentMonOwnerRecord) and the report's own-phase detail
    def write_record(self, root: Path, path: Path, session: str = "MLVAttr3-job-1", job_id: str = "job-1", owner_pid: str = "4321",
                     created: str = "'2026-12-07T10:00:00.654321Z'", module_text: str | None = None) -> dict:
        return self.call(f"$r = Write-AttrCudaPresentMonOwnerRecord -TrustedRoot '{ps(root)}' -Path '{ps(path)}' -SessionName {ps_quote(session)} -JobId {ps_quote(job_id)} "
                         f"-OwnerPid {owner_pid} -OwnerCreatedUtc {created}\n"
                         "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ written = $r.written; error = $r.error }) -Compress))", module_text)

    def record_root(self) -> tuple[Path, Path]:
        root = self.tmp / "agent-root"
        (root / "logs").mkdir(parents=True)
        return root, root / "logs" / "job-1.presentmon-owner.json"

    def test_own_record_writer_writes_the_v1_record(self) -> None:
        root, path = self.record_root()
        got = self.write_record(root, path)
        self.assertEqual(got, {"written": True, "error": None})
        record = json.loads(path.read_text(encoding="utf-8-sig"))
        self.assertEqual(list(record), ["schema", "sessionName", "jobId", "ownerPid", "ownerCreatedUtc", "writtenUtc"])
        self.assertEqual((record["schema"], record["sessionName"], record["jobId"], record["ownerPid"], record["ownerCreatedUtc"]),
                         ("mlvapp.presentmon-session-owner.v1", "MLVAttr3-job-1", "job-1", 4321, "2026-12-07T10:00:00.654321Z"))
        self.assertRegex(record["writtenUtc"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{7}Z$")
        self.assertEqual(sorted(p.name for p in (root / "logs").iterdir()), ["job-1.presentmon-owner.json"], "no tmp file is left beside it")

    def test_own_record_writer_refuses_a_name_that_is_not_an_mlvattr3_session(self) -> None:
        root, path = self.record_root()
        for session, job_id in (("pm2_igs", "pm2_igs"), ("PresentMon", "job-1"), ("MLVAttr3x-job-1", "job-1"), ("MLVAttr3-job 1", "job 1"), ("MLVAttr3-job-1\n", "job-1\n"),
                                ("MLVAttr3-", ""), ("mlvattr3-job-1", "job-1"), ("MLVAttr3-job-2", "job-1")):
            got = self.write_record(root, path, session=session, job_id=job_id)
            self.assertFalse(got["written"], session)
            self.assertIsNotNone(got["error"], session)
        self.assertFalse(path.exists())

    def test_own_record_writer_refuses_a_path_outside_the_root_or_through_a_link(self) -> None:
        root, path = self.record_root()
        outside = self.tmp / "elsewhere"
        outside.mkdir()
        got = self.write_record(root, outside / "job-1.presentmon-owner.json")
        self.assertEqual(got, {"written": False, "error": "path_not_under_root"})
        self.assertEqual(list(outside.iterdir()), [])
        got = self.write_record(root, root / "logs" / "other-name.json")
        self.assertFalse(got["written"], "only <jobId>.presentmon-owner.json is written")
        linked = root / "linked"
        proc = run_pwsh(["-Command", f"New-Item -ItemType Junction -Path '{ps(linked)}' -Target '{ps(outside)}' | Out-Null"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        got = self.write_record(root, linked / "job-1.presentmon-owner.json")
        self.assertEqual(got, {"written": False, "error": "link_below_root"})
        self.assertEqual(list(outside.iterdir()), [], "nothing is written through the junction")

    def test_own_record_writer_replaces_an_existing_record_whole(self) -> None:
        root, path = self.record_root()
        path.write_text('{"schema":"stale","ownerPid":1}', encoding="utf-8")
        got = self.write_record(root, path, owner_pid="777")
        self.assertEqual(got, {"written": True, "error": None})
        record = json.loads(path.read_text(encoding="utf-8-sig"))
        self.assertEqual((record["schema"], record["ownerPid"]), ("mlvapp.presentmon-session-owner.v1", 777), "the last writer wins, whole")
        self.assertEqual(sorted(p.name for p in (root / "logs").iterdir()), ["job-1.presentmon-owner.json"])

    def test_own_record_writer_never_throws(self) -> None:
        root, path = self.record_root()
        for owner_pid, created in (("0", "'2026-12-07T10:00:00.654321Z'"), ("4321", "'not a time'"), ("4321", "$null"), ("-5", "'2026-12-07T10:00:00.654321Z'")):
            got = self.write_record(root, path, owner_pid=owner_pid, created=created)
            self.assertEqual(got["written"], False, (owner_pid, created))
            self.assertIsNotNone(got["error"])
        got = self.call("$r = Write-AttrCudaPresentMonOwnerRecord -TrustedRoot $null -Path $null -SessionName $null -JobId $null\n"
                        "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ written = $r.written; error = $r.error }) -Compress))")
        self.assertFalse(got["written"])
        (root / "logs").rmdir()
        (root / "logs").write_text("a file where the directory should be", encoding="utf-8")
        got = self.write_record(root, path)
        self.assertEqual(got["written"], False)
        self.assertIsNotNone(got["error"])
        self.assertNotIn(str(root), got["error"], "the error is typed and path-free")

    def test_a3_a_rename_that_did_not_land_is_never_reported_written(self) -> None:
        # adversary A3 on 5a67a175 & Codex K6 #4: a move that fails without throwing used to read as written=true; the writer reads back and preserves any pre-existing record without leaving tmp/bak files
        root, path = self.record_root()
        self.assertEqual(self.write_record(root, path, owner_pid="111"), {"written": True, "error": None})
        existing_bytes = path.read_bytes()
        module = MODULE.read_text(encoding="utf-8")
        mutated = mutate(module, "[void](Publish-AttrCudaFileReplace -TrustedRoot $TrustedRoot -Source $tmp -Destination $full -ErrorAction Stop)", "$null = $tmp")
        got = self.write_record(root, path, module_text=mutated)
        self.assertEqual(got["written"], False, got)
        self.assertIsNotNone(got["error"])
        self.assertEqual(path.read_bytes(), existing_bytes)
        self.assertEqual(sorted(p.name for p in (root / "logs").iterdir()), ["job-1.presentmon-owner.json"])

    def test_a5_a_listed_name_with_a_space_is_no_candidate(self) -> None:
        # adversary A5 on 5a67a175: 'MLVAttr3-job-1 Extended' is one session name with a space; the parser returned its prefix
        self.assertEqual(self.names(LOGMAN_HEADER + "MLVAttr3-job-1 Extended                 Trace                         Running\n" + LOGMAN_FOOTER), [])
        self.assertEqual(self.names(listing("PresentMon", "MLVAttr3-job-1")), ["PresentMon", "MLVAttr3-job-1"])

    def test_a11_own_record_writer_refuses_an_impossible_instant(self) -> None:
        root, path = self.record_root()
        got = self.write_record(root, path, created="'2026-13-45T10:00:00.654321Z'")
        self.assertEqual(got, {"written": False, "error": "owner_created_refused"})

    def test_p4_a10_own_record_writer_refuses_a_non_logs_directory_under_root(self) -> None:
        # r2 adversary pass 4 advisory A10: only TrustedRoot\logs\<jobId>.presentmon-owner.json is read by the sweep
        root, _path = self.record_root()
        outbox = root / "outbox"
        outbox.mkdir()
        got = self.write_record(root, outbox / "job-1.presentmon-owner.json")
        self.assertEqual(got, {"written": False, "error": "record_dir_refused"})
        self.assertEqual(list(outbox.iterdir()), [])

    def test_k6_4_failed_owner_record_replace_preserves_existing_record_and_cleans_temp(self) -> None:
        # Codex K6 #4: a failed rename after pre-existing record must preserve the existing record's exact bytes and leave no temp/bak behind
        root, path = self.record_root()
        initial = self.write_record(root, path, owner_pid="111")
        self.assertEqual(initial, {"written": True, "error": None})
        existing_bytes = path.read_bytes()
        # Simulate a failure on replacing $full with $tmp: atomic File::Replace fails closed, preserves $full, and cleans $tmp
        got = self.call(
            "& (Get-Module AttrCudaArtifacts) {\n"
            "  function script:Publish-AttrCudaFileReplace { [CmdletBinding()] param([string]$TrustedRoot, [string]$Source, [string]$Destination)\n"
            "    throw 'stub tmp replace failure' }\n"
            "}\n"
            f"$r = Write-AttrCudaPresentMonOwnerRecord -TrustedRoot '{ps(root)}' -Path '{ps(path)}' -SessionName 'MLVAttr3-job-1' -JobId 'job-1' "
            f"-OwnerPid 4321 -OwnerCreatedUtc '2026-12-07T10:00:00.654321Z'\n"
            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ written = $r.written; error = $r.error }) -Compress))"
        )
        self.assertEqual(got["written"], False, got)
        self.assertEqual(path.read_bytes(), existing_bytes, "existing record bytes must survive")
        self.assertEqual(sorted(p.name for p in (root / "logs").iterdir()), ["job-1.presentmon-owner.json"], "no leftover tmp/bak files")

        # Also test when the existing record is held open without FileShare.Delete
        got_locked = self.call(
            f"$h = [IO.File]::Open('{ps(path)}', [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)\n"
            "try {\n"
            f"  $r = Write-AttrCudaPresentMonOwnerRecord -TrustedRoot '{ps(root)}' -Path '{ps(path)}' -SessionName 'MLVAttr3-job-1' -JobId 'job-1' "
            f"-OwnerPid 4322 -OwnerCreatedUtc '2026-12-07T10:00:00.654321Z'\n"
            "  Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ written = $r.written; error = $r.error }) -Compress))\n"
            "} finally { $h.Dispose() }"
        )
        self.assertEqual(got_locked["written"], False, got_locked)
        self.assertEqual(path.read_bytes(), existing_bytes)
        self.assertEqual(sorted(p.name for p in (root / "logs").iterdir()), ["job-1.presentmon-owner.json"])

    def test_k6_final_tree_kill_throw_keeps_confirmed_exited_false_and_replace_never_vacates(self) -> None:
        # Codex K6 final #1 & #2: if Kill($true) throws on a still-live process, HasExited=$true alone never flips confirmedExited=$true;
        # and updating an existing owner record uses Publish-AttrCudaFileReplace without vacating $full via .bak.
        got_kill = self.call(
            "Add-Type -TypeDefinition 'public class MlvKillThrowProc { private bool _killed = false; public int ExitCode { get { return 1; } } "
            "public bool HasExited { get { return _killed; } } "
            "public bool WaitForExit(int ms) { return false; } "
            "public void Kill(bool entireProcessTree) { _killed = true; throw new System.ComponentModel.Win32Exception(5); } "
            "public void Dispose() { } }'\n"
            "$p = [MlvKillThrowProc]::new()\n"
            "$r = Wait-AttrCudaChildProcessExit -Process $p -TimeoutMs 10 -KillWaitMs 10\n"
            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject $r -Compress))"
        )
        self.assertFalse(got_kill["confirmedExited"], got_kill)
        self.assertEqual(got_kill["error"], "kill_failed", got_kill)

        got_exited_before_kill = self.call(
            "Add-Type -TypeDefinition 'public class MlvExitedBeforeKillProc { public int ExitCode { get { return 0; } } "
            "public bool HasExited { get { return true; } } "
            "public bool WaitForExit(int ms) { return false; } "
            "public void Kill(bool entireProcessTree) { } "
            "public void Dispose() { } }'\n"
            "$p = [MlvExitedBeforeKillProc]::new()\n"
            "$r = Wait-AttrCudaChildProcessExit -Process $p -TimeoutMs 10 -KillWaitMs 10\n"
            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject $r -Compress))"
        )
        self.assertFalse(got_exited_before_kill["confirmedExited"], got_exited_before_kill)

        logman_mutated = mutate(
            MODULE.read_text(encoding="utf-8"),
            "$child = [Diagnostics.Process]::Start($startInfo)",
            "$child = [MlvLogmanKillThrowProc]::new()",
        )
        got_logman_kill = self.call(
            "Add-Type -TypeDefinition 'public class MlvLogmanKillThrowProc { private bool _killed = false; "
            "public int ExitCode { get { return 1; } } "
            "public bool HasExited { get { return _killed; } } "
            "public System.IO.StreamReader StandardOutput { get { return new System.IO.StreamReader(System.IO.Stream.Null); } } "
            "public System.IO.StreamReader StandardError { get { return new System.IO.StreamReader(System.IO.Stream.Null); } } "
            "public bool WaitForExit(int ms) { return false; } "
            "public void Kill(bool entireProcessTree) { _killed = true; throw new System.ComponentModel.Win32Exception(5); } "
            "public void Dispose() { } }'\n"
            "$r = Invoke-AttrCudaLogman -Argument @('query','-ets') -TimeoutSeconds 1\n"
            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ confirmedExited = $r.confirmedExited; timedOut = $r.timedOut; error = $r.error }) -Compress))",
            module_text=logman_mutated,
        )
        self.assertTrue(got_logman_kill["timedOut"], got_logman_kill)
        self.assertFalse(got_logman_kill["confirmedExited"], got_logman_kill)

        root, path = self.record_root()
        self.assertEqual(self.write_record(root, path, owner_pid="111"), {"written": True, "error": None})
        existing_bytes = path.read_bytes()
        got_replace = self.call(
            "$global:mlvReplaceCalls = 0; $global:mlvMoveCalls = 0\n"
            "& (Get-Module AttrCudaArtifacts) {\n"
            "  function script:Publish-AttrCudaFileReplace { [CmdletBinding()] param([string]$TrustedRoot, [string]$Source, [string]$Destination)\n"
            "    $global:mlvReplaceCalls++; throw 'stub atomic replace failure' }\n"
            "  function script:Publish-AttrCudaFileMoveNonOverwriting { [CmdletBinding()] param([string]$Source, [string]$Destination)\n"
            "    $global:mlvMoveCalls++; throw 'existing record update must use Publish-AttrCudaFileReplace' }\n"
            "}\n"
            f"$r = Write-AttrCudaPresentMonOwnerRecord -TrustedRoot '{ps(root)}' -Path '{ps(path)}' -SessionName 'MLVAttr3-job-1' -JobId 'job-1' "
            f"-OwnerPid 4321 -OwnerCreatedUtc '2026-12-07T10:00:00.654321Z'\n"
            "Write-Output ('JSON=' + (ConvertTo-Json -InputObject ([ordered]@{ written = $r.written; error = $r.error; replaceCalls = $global:mlvReplaceCalls; moveCalls = $global:mlvMoveCalls }) -Compress))"
        )
        self.assertEqual(got_replace["replaceCalls"], 1, got_replace)
        self.assertEqual(got_replace["moveCalls"], 0, got_replace)
        self.assertEqual(got_replace["written"], False, got_replace)
        self.assertEqual(path.read_bytes(), existing_bytes)
        self.assertEqual(sorted(p.name for p in (root / "logs").iterdir()), ["job-1.presentmon-owner.json"])

    def test_own_phase_failures_are_named_in_the_report_detail(self) -> None:
        got = self.sweep_detail("[ordered]@{ ran = $false; skippedReason = 'presentmon_process_alive'; livePresentMonProcessIds = @(195968); remaining = @(); deferred = @(); "
                                "ownPhase = [ordered]@{ ran = $true; listError = 'logman query -ets exit=1'; foreignLost = @('pm2_igs'); "
                                "sessions = @([ordered]@{ name = 'MLVAttr3-a'; verdict = 'stop_failed' }, [ordered]@{ name = 'MLVAttr3-b'; verdict = 'swept' }) } }")
        self.assertEqual(got["reason"], "PresentMon output does not exist: X [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=presentmon_process_alive "
                                        "ownStopFailed=MLVAttr3-a ownListError=logman query -ets exit=1 foreignLost=pm2_igs livePids=195968]")

    def test_p2_a9_every_unresolved_own_session_and_the_phase_error_are_named(self) -> None:
        got = self.sweep_detail("[ordered]@{ ran = $true; ownPhase = [ordered]@{ error = 'phase_failed'; sessions = @("
                                "[ordered]@{ name = 'MLVAttr3-a'; verdict = 'aborted_agent_markers_unresolved'; actions = @([ordered]@{ method = 'presentmon_terminate'; exitCode = 1 }) }, "
                                "[ordered]@{ name = 'MLVAttr3-b'; verdict = 'verdict_failed'; actions = @() }, "
                                "[ordered]@{ name = 'MLVAttr3-c'; verdict = 'aborted_owner_alive'; actions = @() }) } }")
        self.assertEqual(got["reason"], "PresentMon output does not exist: X [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: ownStopFailed=MLVAttr3-a ownVerdictFailed=MLVAttr3-b ownError=phase_failed]")

    def test_own_phase_failure_alone_makes_a_detail(self) -> None:
        got = self.sweep_detail("[ordered]@{ ran = $true; ownPhase = [pscustomobject]@{ sessions = @([pscustomobject]@{ name = 'MLVAttr3-a'; verdict = 'stop_failed' }) } }")
        self.assertEqual(got["reason"], "PresentMon output does not exist: X [PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: ownStopFailed=MLVAttr3-a]")

    def test_a_clean_own_phase_adds_nothing(self) -> None:
        got = self.sweep_detail("[ordered]@{ ran = $true; ownPhase = [ordered]@{ ran = $true; listError = $null; foreignLost = @(); sessions = @([ordered]@{ name = 'MLVAttr3-a'; verdict = 'swept' }) } }")
        self.assertTrue(got["same"])


# --------------------------------------------------------------------------------------------------------------------- the sweep in Start-PresentMonCapture
@requires_windows_pwsh
class SweepExecutedTests(SliceHarness, unittest.TestCase):
    """Item 1: the REAL Start-PresentMonCapture and Invoke-PresentMonOrphanSweep, run against a .cmd PresentMon (it logs its argv and, for --terminate_existing_session, records
    the termination), a Get-Process stub (the alive PresentMon pids) and a logman stub (a session list that the terminations edit)."""

    def setUp(self) -> None:
        self.make_slice_dir()

    def run_start(self, name: str, sessions: tuple[str, ...] = ("PresentMon", "MLVAttr3-old-killed-job", "Circular Kernel Context Logger"), live_pids: tuple[int, ...] = (),
                  helper_works: bool = True, logman_stop_works: bool = True, enabled: bool = True, get_process_throws: bool = False, logman_query_fails: bool = False, live_from_second_check: bool = False,
                  text: str | None = None, extra_from_query: int = 0, live_after_terminate_of: str | None = None, query_exits: dict[int, int] | None = None,
                  logman_hangs: bool = False, logman_stop_hangs: bool = False, logman_timeout_seconds: int = 0,
                  others: tuple[tuple[int, str, str | None], ...] = (), services: tuple[tuple[int, str], ...] = (), service_lookup_fails: bool = False,
                  processes: tuple[tuple[int, str, int, int | None], ...] = (), process_lookup_fails: bool = False,
                  go_live_as: tuple[int, str, str | None] | None = None, command_lines: tuple[tuple[int | str, str], ...] = (), command_line_query_fails_from: int = 0,
                  go_live_command_line: str | None = None, pm_name: str = STUB_EXE, presentmon_sha: str | None = None,
                  pinned_copies: tuple[Path, ...] = (), session_ids: dict[int, int | str | None] | None = None,
                  job_session: int | str | None = None, command_line_names: dict[int, str] | None = None, start_times: dict | None = None,
                  cim_created: dict | None = None, go_live_from_snapshot: int = 0, reread_start_times: dict | None = None,
                  extra_guard_pids: tuple[str, ...] = (), root_setup: str | None = None, cim_hook: str = "",
                  terminate_also: tuple[str, str] | None = None, query_empty: tuple[int, ...] = (), query_header_only: tuple[int, ...] = ()) -> tuple[int, dict, Path, str]:
        # BACHELOR-PRESENTMON-SWEEP-UNREACHABLE-1: `root_setup` (PowerShell, run before the job's functions) defines the agent root $Root (d\root, with logs\ and running\) and the
        # job id, and writes the owner records and agent markers a case needs; None leaves $Root undefined, as every earlier case had it. `cim_hook` is PowerShell run first in
        # the stub's filtered Get-CimInstance (after $want is read): a case answers the owner-liveness reads and the job's own row from it. `terminate_also` = (a, b): the
        # PresentMon helper's terminate of a also ends b (a misbehaving stop that takes a foreign session with it).
        # r5 (sol B1 on 2c226cd8): a process is (pid, creation instant). Every Get-Process row has a StartTime and every Win32_Process row a CreationDate; by default both are the same
        # instant (the pid's `processes` creation stamp, else 2026-10-27T00:00 + pid seconds), so a row read before the enumeration is that process's. `start_times` overrides a pid's
        # StartTime (None: unreadable) and `cim_created` its command-line row's CreationDate (a reused pid: another, earlier process); stamps are written as for `processes`.
        # `reread_start_times` gives the StartTime a FRESH `Get-Process -Id` read returns for a pid (the process exited and another took the pid between the snapshot's two reads)
        # go_live_from_snapshot=N makes the go-live process (and its command-line row) appear from the Nth Get-Process / command-line query on (1 the scope choice, 2 the post-listing check)
        # r4: `session_ids` gives a process row (others / go_live_as, by pid) its SessionId: an int, None (a null value) or SESSION_THROWS (the getter throws); a pid not in it has none at all.
        # `job_session` adds the sweeping job's own row ($PID) to Get-Process with that SessionId (None: no row, as before -- the job's session is then unknown)
        # r2: `processes` are the Win32_Process rows (id, name, parent id, creation minute or None for an unreadable CreationDate) the parent read sees; `go_live_as` is the process that appears
        # once live_after_terminate_of is terminated (default: the pinned image, pid 5151)
        # r3: `command_lines` are the rows (pid, CommandLine) of the snapshot's ONE unfiltered Win32_Process query (a process without a row reads as an unreadable command line);
        # `go_live_command_line` is the go-live process's row once it appears; command_line_query_fails_from=N makes that query fail from its Nth call on (0: never); `pm_name` is the
        # configured -PresentMonName (the stub executable's name in the cache); `presentmon_sha` is the job's pinned $PresentMonSha (None: unset; "PINNED": the stub's own SHA-256);
        # `pinned_copies` are byte copies of the stub written elsewhere (another harness's renamed copy of the pinned binary)
        d = self.stmp / name
        (d / "cache").mkdir(parents=True)
        (d / "legOut").mkdir()
        (d / "sessions.txt").write_text("\n".join(sessions) + "\n", encoding="utf-8")
        (d / "terminated.txt").write_text("", encoding="utf-8")
        (d / "stopped.txt").write_text("", encoding="utf-8")
        (d / "calls.log").write_text("", encoding="utf-8")
        record = f"echo %2>>\"{d / 'terminated.txt'}\"\r\n" if helper_works else ""
        # a PresentMon process that appears once the helper has been asked to terminate this session (another capture starting mid-sweep)
        goes_live = f"if /i \"%2\"==\"{live_after_terminate_of}\" echo x>\"{d / 'go-live.txt'}\"\r\n" if live_after_terminate_of else ""
        if terminate_also is not None:
            # terminate_also[1] may name several sessions (space-separated)
            goes_live += f"if /i \"%2\"==\"{terminate_also[0]}\" for %%x in ({terminate_also[1]}) do echo %%x>>\"{d / 'terminated.txt'}\"\r\n"
        own_record = d / "root" / "logs" / "the-new-job.presentmon-owner.json"
        # with an agent root, the spawn notes whether the job's own owner record already existed when PresentMon was started
        spawn_branch = "if errorlevel 1 goto mlvspawn\r\n" if root_setup is not None else "if errorlevel 1 exit /b 0\r\n"
        spawn_label = (f":mlvspawn\r\nif exist \"{own_record}\" (echo present>\"{d / 'spawn-saw.txt'}\") else (echo absent>\"{d / 'spawn-saw.txt'}\")\r\nexit /b 0\r\n"
                       if root_setup is not None else "")
        if root_setup is not None:
            (d / "root" / "logs").mkdir(parents=True)
            (d / "root" / "running").mkdir()
        (d / "cache" / pm_name).write_text(
            "@echo off\r\n"
            f"echo %*>>\"{d / 'calls.log'}\"\r\n"
            "echo %* | findstr /c:\"--terminate_existing_session\" >nul\r\n"
            + spawn_branch
            + goes_live + record + ("exit /b 0\r\n" if helper_works else "exit /b 1\r\n") + spawn_label, encoding="ascii")
        pinned_bytes = (d / "cache" / pm_name).read_bytes()
        for copy in pinned_copies:
            copy.parent.mkdir(parents=True, exist_ok=True)
            copy.write_bytes(pinned_bytes)
        if presentmon_sha == "PINNED":
            presentmon_sha = hashlib.sha256(pinned_bytes).hexdigest().upper()
        exits = "; ".join(f"{k} = {v}" for k, v in (query_exits or {}).items())
        logman_stub = write_logman_stub(d, (
            f"$d = '{ps(d)}'\n"
            "$a = @($args)\n"
            "if ($a[0] -eq 'query') {\n"
            + ("    Write-Output 'ERROR: stub logman query failure'; exit 1\n" if logman_query_fails else
               ("    Start-Sleep -Seconds 60\n" if logman_hangs else "")
               + "    Add-Content -LiteralPath (Join-Path $d 'queries.txt') -Value 'q'\n"
               "    $qn = @(Get-Content -LiteralPath (Join-Path $d 'queries.txt')).Count\n"
               f"    $exits = @{{ {exits} }}\n"
               "    if ($exits.ContainsKey($qn)) { Write-Output 'ERROR: stub transient logman failure'; exit $exits[$qn] }\n"
               # query_empty: an answer that exits 0 with no text at all (no table)
               + f"    if (@({', '.join(str(q) for q in query_empty) or '0'}) -contains $qn) {{ exit 0 }}\n"
               # query_header_only: exits 0 with header and 79-dash rule only (no rows, no blank line, no footer)
               + f"    if (@({', '.join(str(q) for q in query_header_only) or '0'}) -contains $qn) {{ Write-Output \"{LOGMAN_HEADER.rstrip().replace(chr(10), '`n')}\"; exit 0 }}\n"
               "    $gone = @(Get-Content -LiteralPath (Join-Path $d 'terminated.txt')) + @(Get-Content -LiteralPath (Join-Path $d 'stopped.txt'))\n"
               "    $live = @(Get-Content -LiteralPath (Join-Path $d 'sessions.txt') | Where-Object { $_ -and ($gone -notcontains $_.Trim()) })\n"
               # another job's capture starting between the scan and a later listing: its session is listed from the Nth query on
               f"    if ({extra_from_query} -gt 0 -and $qn -ge {extra_from_query}) {{ $live += 'MLVAttr3-another-live-job' }}\n"
               f"    $text = \"{LOGMAN_HEADER.replace(chr(10), '`n')}\"\n"
               # the real layout: a name wider than the 40-column field is printed in full, then ONE space
               "    foreach ($n in $live) { $text += ($(if ($n.Length -lt 40) { $n.PadRight(40) } else { $n + ' ' }) + \"Trace                         Running`n\") }\n"
               # the real layout: one blank line between the rows and the footer (LOGMAN_FOOTER)
               "    Write-Output ($text + \"`nThe command completed successfully.\"); exit 0\n")
            + "}\n"
            "if ($a[0] -eq 'stop') {\n"
            + ("    Start-Sleep -Seconds 60\n" if logman_stop_hangs else "")
            + ("    Add-Content -LiteralPath (Join-Path $d 'stopped.txt') -Value $a[1]; exit 0\n" if logman_stop_works else
               "    Write-Output 'ERROR: stub logman stop failure'; exit 1\n")
            + "}\n"
            "exit 0\n"))
        body = text if text is not None else TEMPLATE
        pids = ", ".join(str(p) for p in live_pids)
        # UM-SWEEP-OWNER-PRESENTMONSERVICE-1: other processes whose name merely starts with PresentMon (the owner's PresentMonService), as (id, name, path-or-None-or-UNREADABLE).
        # UNREADABLE is a real unreadable path: the Path getter throws, as it does for a SYSTEM process read by a non-elevated agent.
        extra = ""
        denied_type = ""

        sessions = dict(session_ids or {})
        if job_session is not None:
            sessions["$PID"] = job_session

        def session_member(i: int | str) -> str:
            if i not in sessions or sessions[i] == SESSION_THROWS:
                return ""
            return f"; SessionId = {('$null' if sessions[i] is None else sessions[i])}"

        created_by_pid = {i: m for i, _n, _pp, m in processes if m is not None}

        def stamp(v) -> str:
            # a creation stamp as PowerShell: None ($null), ("sec", n) (base + n seconds), an int (base + n minutes, local), "local:<iso>" (that instant as a local DateTime), an ISO string
            if v is None:
                return "$null"
            if v == LATE:
                return "(Get-MlvLateStamp)"
            if isinstance(v, tuple):
                return f"(Get-Date '2026-10-27T00:00:00').AddSeconds({v[1]})"
            if isinstance(v, str) and v.startswith("local:"):
                return f"[DateTimeOffset]::Parse('{v[6:]}').LocalDateTime"
            if isinstance(v, str):
                return f"[DateTimeOffset]::Parse('{v}')"
            return f"(Get-Date '2026-10-27T00:00:00').AddMinutes({v})"

        def default_created(i: int | str):
            return created_by_pid.get(i, ("sec", i if isinstance(i, int) else 0))

        def start_expr(i: int | str) -> str:
            return stamp((start_times or {})[i]) if i in (start_times or {}) else stamp(default_created(i))

        def cim_created_expr(i: int | str) -> str:
            return stamp((cim_created or {})[i]) if i in (cim_created or {}) else stamp(default_created(i))

        def process_row(i: int, n: str, pth: str | None) -> str:
            nonlocal denied_type
            throws = sessions.get(i) == SESSION_THROWS
            if pth == UNREADABLE or throws:
                # a .NET property that throws, like Process.Path on a process the caller may not open (PowerShell reads a throwing getter as $null -- measured on pwsh 7.6 -- which is also what a real unreadable Path yields)
                # r4: MlvDeniedSessionProcess's SessionId getter throws too (the session probe's failure case); MlvDeniedProcess's SessionId is a plain value (null when not given)
                denied_type = ("Add-Type -TypeDefinition 'public class MlvDeniedProcess { public int Id; public string Name; public object SessionId; public object StartTime; "
                               "public string Path { get { throw new System.UnauthorizedAccessException(\"Access is denied\"); } } } "
                               "public class MlvDeniedSessionProcess { public int Id; public string Name; public object StartTime; "
                               "public string Path { get { throw new System.UnauthorizedAccessException(\"Access is denied\"); } } "
                               "public object SessionId { get { throw new System.UnauthorizedAccessException(\"Access is denied\"); } } }'\n")
                return f"[{'MlvDeniedSessionProcess' if throws else 'MlvDeniedProcess'}]@{{ Id = {i}; Name = '{n}'; StartTime = {start_expr(i)}{session_member(i)} }}"
            return f"[pscustomobject]@{{ Id = {i}; Name = '{n}'; Path = {('$null' if pth is None else ps_quote(pth))}; StartTime = {start_expr(i)}{session_member(i)} }}"

        for i, n, pth in others:
            extra += f"    $all += {process_row(i, n, pth)}\n"
        if job_session is not None:
            job_row = process_row("$PID", "pwsh", JOB_IMAGE)
            extra += f"    $all += {job_row}\n"
        names_by_pid: dict[int | str, str] = {i: n for i, n, _p in others}
        names_by_pid["$PID"] = "pwsh"

        def cim_name(i: int | str) -> str:
            return (command_line_names or {}).get(i, names_by_pid.get(i, "") + ".exe")

        go_live_row = (process_row(*go_live_as) if go_live_as is not None
                       else f"[pscustomobject]@{{ Id = 5151; Name = [IO.Path]::GetFileNameWithoutExtension($PresentMonName); Path = $null; StartTime = {start_expr(5151)} }}")
        go_live_pid = (go_live_as or (5151,))[0]
        go_live_when = (f"((Test-Path -LiteralPath '{ps(d / 'go-live.txt')}') -or ({go_live_from_snapshot} -gt 0 -and $global:getProcessCalls -ge {go_live_from_snapshot}))")
        go_live_cim_when = (f"((Test-Path -LiteralPath '{ps(d / 'go-live.txt')}') -or ({go_live_from_snapshot} -gt 0 -and $global:commandLineQueries -ge {go_live_from_snapshot}))")
        service_rows = "; ".join(f"@{{ ProcessId = {i}; Name = '{n}' }}" for i, n in services)
        # a creation stamp is a minute offset (a local DateTime), None (unreadable), or an ISO string with an offset (a DateTimeOffset: the instant is fixed whatever the host's zone)
        process_rows = "; ".join(f"@{{ ProcessId = {i}; Name = '{n}'; ParentProcessId = {pp}; CreationMinute = {('$null' if m is None else (ps_quote(m) if isinstance(m, str) else m))} }}" for i, n, pp, m in processes)
        fixture_pids = sorted({p for p in (*(i for i, _n, _p in others), *(i for i, _n, _pp, _m in processes), *(pp for _i, _n, pp, _m in processes), *live_pids, go_live_pid,
                                           *(i for i, _n in services), *(i for i, _c in command_lines), *(session_ids or {}), *(start_times or {}), *(cim_created or {}),
                                           *(reread_start_times or {})) if isinstance(p, int)})
        guard_pids = ", ".join([str(p) for p in fixture_pids] + list(extra_guard_pids))
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"if (@({guard_pids}) -contains $PID) {{ Write-Output \"PID_COLLISION=$PID\"; exit {PID_COLLISION_EXIT} }}\n"
            "function Get-MlvLateStamp { if ($null -eq $global:mlvLateStamp) { $global:mlvLateStamp = Get-Date }; return $global:mlvLateStamp }\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            "function Test-AttrCudaPresentMonTraceReady($Proc) { [pscustomobject]@{ ready = $true; detail = 'stub' } }\n"
            f"$traceFile = '{ps(d / 'trace.log')}'\n"
            # r5 (BACHELOR-CUDA-CANDIDATE-HASH-TRACE-1): the job's own trace file, which the module's traced readers (Get-AttrCudaFileSha256Blocks -TracePath $Trace) write to
            f"$Trace = '{ps(d / 'job-trace.txt')}'\n"
            "function Write-JobTrace([string]$Message) { Add-Content -LiteralPath $traceFile -Value $Message }\n"
            + denied_type +
            "function Get-Process {\n"
            "    [CmdletBinding()] param([string[]]$Name, [int[]]$Id)\n"
            # r5: a fresh -Id read is no new snapshot (the counter counts snapshots)
            "    if (-not $Id) { $global:getProcessCalls = 1 + [int]$global:getProcessCalls }\n"
            + ("    throw 'stub Get-Process failure'\n" if get_process_throws else
               "    $all = @()\n"
               f"    if {go_live_when} {{ $all += {go_live_row} }}\n"
               + extra
               + ("    if ($global:getProcessCalls -ge 2) {\n" if live_from_second_check else "    if ($true) {\n")
               + f"        foreach ($p in @({pids})) {{ $all += [pscustomobject]@{{ Id = [int]$p; Name = [IO.Path]::GetFileNameWithoutExtension($PresentMonName); Path = $null; StartTime = (Get-Date '2026-10-27T00:00:00').AddSeconds([int]$p) }} }}\n"
               "    }\n"
               # the real cmdlet honours -Name (a wildcard on the image name): a process whose name does not match is never returned
               + ("    if ($Id) {\n"
                  "        $found = @($all | Where-Object { $Id -contains [int]$_.Id })\n"
                  "        if ($found.Count -eq 0) { Write-Error \"Cannot find a process with the process identifier $Id.\"; return }\n"
                  + "".join(f"        if ($Id -contains {i}) {{ return [pscustomobject]@{{ Id = {i}; Name = $found[0].Name; StartTime = {stamp(s)} }} }}\n" for i, s in (reread_start_times or {}).items())
                  + "        return $found\n"
                  "    }\n")
               + "    $all | Where-Object { $p = $_; (-not $Name) -or (@($Name | Where-Object { $p.Name -like $_ }).Count -gt 0) }\n")
            + "}\n"
            # the real cmdlet reads Win32_Service by a WQL filter; a failure is a non-terminating error that -ErrorAction Stop turns into a throw
            "function Get-CimInstance {\n"
            "    [CmdletBinding()] param([string]$ClassName, [string]$Filter, [string[]]$Property)\n"
            "    $global:getCimCalls = 1 + [int]$global:getCimCalls\n"
            # r3: the snapshot's unfiltered command-line query (ProcessId, CommandLine for every process); a failure is the whole query failing, as for an access-denied WMI namespace
            "    if ($ClassName -eq 'Win32_Process' -and -not $Filter) {\n"
            "        $global:commandLineQueries = 1 + [int]$global:commandLineQueries\n"
            f"        if ({command_line_query_fails_from} -gt 0 -and $global:commandLineQueries -ge {command_line_query_fails_from}) {{ Write-Error 'stub Win32_Process command-line query failure'; return }}\n"
            # r4: each row carries its image name (<name>.exe, from the process table above; command_line_names overrides it -- a reused pid's stale row)
            + "".join(f"        [pscustomobject]@{{ ProcessId = {i}; CommandLine = {ps_quote(c)}; Name = {ps_quote(cim_name(i))}; CreationDate = {cim_created_expr(i)} }}\n" for i, c in command_lines)
            + (f"        if {go_live_cim_when} {{ [pscustomobject]@{{ ProcessId = {go_live_pid}; CommandLine = {ps_quote(go_live_command_line)}; Name = {ps_quote((go_live_as[1] if go_live_as else '') + '.exe')}; CreationDate = {cim_created_expr(go_live_pid)} }} }}\n" if go_live_command_line else "")
            + "        return\n"
            "    }\n"
            + ("    if ($ClassName -eq 'Win32_Service') { Write-Error 'stub Get-CimInstance failure'; return }\n" if service_lookup_fails else "")
            + ("    if ($ClassName -eq 'Win32_Process') { Write-Error 'stub Win32_Process failure'; return }\n" if process_lookup_fails else "")
            + "    $want = [int]([regex]::Match($Filter, 'ProcessId\\s*=\\s*(\\d+)').Groups[1].Value)\n"
            + cim_hook +
            # r2: the parent read (Win32_Process: ParentProcessId, Name, CreationDate as a DateTime, like the real CIM class)
            f"    if ($ClassName -eq 'Win32_Process') {{\n"
            f"        $processRows = @({process_rows})\n"
            "        foreach ($r in $processRows) { if ($r.ProcessId -eq $want) { [pscustomobject]@{ Name = $r.Name; ProcessId = $r.ProcessId; ParentProcessId = $r.ParentProcessId; "
            "CreationDate = $(if ($null -eq $r.CreationMinute) { $null } elseif ($r.CreationMinute -is [string] -and $r.CreationMinute -ceq '" + LATE + "') { Get-MlvLateStamp } elseif ($r.CreationMinute -is [string] -and $r.CreationMinute.StartsWith('local:')) { [DateTimeOffset]::Parse($r.CreationMinute.Substring(6)).LocalDateTime } elseif ($r.CreationMinute -is [string]) { [DateTimeOffset]::Parse($r.CreationMinute) } else { (Get-Date '2026-10-27T00:00:00').AddMinutes([int]$r.CreationMinute) }) } } }\n"
            "        return\n"
            "    }\n"
            + "    if ($ClassName -ne 'Win32_Service') { throw \"the sweep asked CIM for $ClassName\" }\n"
            f"    $services = @({service_rows})\n"
            # r4: the held-process check reads every service in ONE unfiltered query
            "    foreach ($s in $services) { if (-not $Filter -or $s.ProcessId -eq $want) { [pscustomobject]@{ Name = $s.Name; ProcessId = $s.ProcessId } } }\n"
            "}\n"
            # the sweep's wrappers run an executable (bounded by a deadline), so the stub is one: a .cmd shim around a pwsh script
            + f"$presentMonLogmanPath = '{ps(logman_stub)}'\n"
            + (f"$presentMonLogmanTimeoutSeconds = {logman_timeout_seconds}\n" if logman_timeout_seconds else "")
            + f"$Cache ='{ps(d / 'cache')}'\n$PresentMonName = '{pm_name}'\n$ExeName = 'MLVApp.exe'\n$PresentMonTimedSeconds = 60\n"
            + (f"$PresentMonSha = '{presentmon_sha}'\n" if presentmon_sha else "")
            + "$PresentMonSessionName = 'MLVAttr3-the-new-job'\n$PresentMonTerminateOnProcExit = $true\n"
            f"$legOut = '{ps(d / 'legOut')}'\n"
            "$presentMonPath = Join-Path $legOut 'presentmon.csv'\n"
            "$presentMonStdoutPath = Join-Path $legOut 'presentmon-stdout.txt'\n$presentMonStderrPath = Join-Path $legOut 'presentmon-stderr.txt'\n"
            "$presentMonTraceReadiness = [ordered]@{}\n$presentMonStreams = [ordered]@{ csvSeenDuringReadiness = $false }\n"
            + ("$presentMonOrphanSweep = [ordered]@{}\n" if enabled else "")
            + (f"$Root = '{ps(d / 'root')}'\n$JobId = 'the-new-job'\nWrite-Output \"PROBE_PID=$PID\"\n" + root_setup + "\n" if root_setup is not None else "")
            + presentmon_functions(body) + "\n"
            "$proc = Start-PresentMonCapture $presentMonPath\n"
            "[void]$proc.WaitForExit(20000)\n"
            "[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)\n"
            "if ($null -ne $presentMonOrphanSweep) { Write-Output ('SWEEP=' + ($presentMonOrphanSweep | ConvertTo-Json -Depth 9 -Compress)) }\n", encoding="utf-8")
        for _attempt in range(PID_COLLISION_ATTEMPTS):
            proc = run_pwsh(["-File", str(script)])
            if not (proc.returncode == PID_COLLISION_EXIT and "PID_COLLISION=" in proc.stdout):
                break
        else:
            raise AssertionError(f"the probe's $PID equalled a fixture pid on every one of {PID_COLLISION_ATTEMPTS} attempts: {proc.stdout}")
        sweep: dict = {}
        for line in proc.stdout.splitlines():
            if line.startswith("SWEEP="):
                sweep = json.loads(line[len("SWEEP="):])
        return proc.returncode, sweep, d, proc.stdout + proc.stderr

    @staticmethod
    def calls(d: Path) -> list[str]:
        return [l.strip() for l in (d / "calls.log").read_text(encoding="utf-8").splitlines() if l.strip()]

    @staticmethod
    def terminated_names(calls: list[str]) -> list[str]:
        return [m.group(1) for c in calls if (m := re.search(r"--session_name (\S+) --terminate_existing_session", c))]

    def test_orphans_with_no_presentmon_process_alive_are_swept_before_the_spawn(self) -> None:
        code, sweep, d, out = self.run_start("swept")
        self.assertEqual(code, 0, out)
        calls = self.calls(d)
        self.assertEqual(self.terminated_names(calls), ["PresentMon", "MLVAttr3-old-killed-job"], "the default session and the leftover job session, never the unrelated kernel logger")
        spawn = [i for i, c in enumerate(calls) if "--process_name" in c]
        self.assertEqual(len(spawn), 1)
        self.assertTrue(all(i < spawn[0] for i, c in enumerate(calls) if "--terminate_existing_session" in c), "every sweep action precedes the spawn")
        self.assertTrue(sweep["ran"])
        self.assertIsNone(sweep["skippedReason"])
        self.assertEqual(sweep["listed"], ["PresentMon", "MLVAttr3-old-killed-job"])
        self.assertEqual([(a["session"], a["method"], a["exitCode"]) for a in sweep["actions"]], [("PresentMon", "presentmon_terminate", 0), ("MLVAttr3-old-killed-job", "presentmon_terminate", 0)])
        self.assertEqual(sweep["remaining"], [])
        self.assertIsNone(sweep["error"])
        trace = (d / "trace.log").read_text(encoding="utf-8")
        self.assertIn("step presentmon-orphan-sweep", trace)
        self.assertIn("PresentMon", trace)

    def test_a_live_presentmon_process_is_never_swept(self) -> None:
        code, sweep, d, out = self.run_start("live", live_pids=(4242,))
        self.assertEqual(code, 0, out)
        calls = self.calls(d)
        self.assertEqual(self.terminated_names(calls), [], "another capture may own a session: nothing is terminated")
        self.assertEqual(len([c for c in calls if "--process_name" in c]), 1, "the capture itself still starts")
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "and logman stop is not used either")
        self.assertFalse(sweep["ran"])
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual(sweep["livePresentMonProcessIds"], [4242])
        self.assertEqual(sweep["actions"], [])
        self.assertIn("presentmon_process_alive", (d / "trace.log").read_text(encoding="utf-8"))

    # --- UM-SWEEP-OWNER-PRESENTMONSERVICE-1: the liveness check is a live CAPTURE-MODE PresentMon (the pinned executable), never a process that merely starts with "PresentMon"
    # r2 (hub ruling on sol blocker 1 / fable): a PresentMon* process is NOT live only when it is POSITIVELY the owner's service (its pid is a registered Windows service's ProcessId) or its path is
    # readable and it is not a capture image; an unreadable path with no service registration is live (the sweep never touches a host it cannot identify)
    SERVICE = (7001, "PresentMonService", "C:\\Program Files\\Intel\\PresentMonService.exe")
    SERVICE_ROW = ((7001, "PresentMonService"),)
    SERVICE_UNREADABLE = (7001, "PresentMonService", UNREADABLE)
    # r2: the Bachelor shape as Win32_Process sees it -- PresentMonService (7001) under IntelGraphicsSoftware.Service.exe (900), the parent started first
    INTEL_TREE = ((7001, "PresentMonService", 900, 10), (900, "IntelGraphicsSoftware.Service.exe", 4, 5))
    INTEL_DETAIL = {"name": "PresentMonService", "pid": 7001, "pathReadable": False, "reason": "unreadable_path_not_a_registered_service",
                    "nonCaptureIdentity": "intel_graphics_presentmonservice", "parentName": "IntelGraphicsSoftware.Service.exe", "parentPid": 900, "identityError": None}
    # Dot's repro (#707): a second harness started with the permitted -PresentMonName PresentMon-custom.exe owns a live MLVAttr3-* capture; the name misses the capture-image pattern
    CUSTOM_UNREADABLE = (6100, "PresentMon-custom", UNREADABLE)
    CUSTOM_READABLE = (6100, "PresentMon-custom", "C:\\other-harness\\cache\\PresentMon-custom.exe")

    def test_an_owner_presentmonservice_does_not_skip_the_sweep(self) -> None:
        # Bachelor, 2026-10-03: the always-running PresentMonService matched `PresentMon*` and skipped the sweep on both legs
        code, sweep, d, out = self.run_start("service-alive", others=(self.SERVICE,), services=self.SERVICE_ROW)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["PresentMon", "MLVAttr3-old-killed-job"], "the orphans are swept with the service running")
        self.assertTrue(sweep["ran"], sweep)
        self.assertIsNone(sweep["skippedReason"])
        self.assertEqual(sweep["livePresentMonProcessIds"], [], "the service is not a live capture")
        self.assertEqual(sweep["excludedPresentMonProcesses"], [{"name": "PresentMonService", "pid": 7001, "service": "PresentMonService", "pathReadable": True, "nonCaptureIdentity": "registered_service"}], "recorded as evidence: name, pid, service, pathReadable (never the path)")
        self.assertEqual(sweep["remaining"], [])
        self.assertIn("excluded=PresentMonService:7001", (d / "trace.log").read_text(encoding="utf-8"))

    def test_a_registered_service_with_an_unreadable_path_does_not_skip_the_sweep(self) -> None:
        # the Bachelor shape: the non-elevated agent cannot read the SYSTEM service's path, but the pid is a registered service's pid
        code, sweep, d, out = self.run_start("service-unreadable", others=(self.SERVICE_UNREADABLE,), services=self.SERVICE_ROW)
        self.assertEqual(code, 0, out)
        self.assertTrue(sweep["ran"], sweep)
        self.assertEqual(self.terminated_names(self.calls(d)), ["PresentMon", "MLVAttr3-old-killed-job"])
        self.assertEqual(sweep["excludedPresentMonProcesses"], [{"name": "PresentMonService", "pid": 7001, "service": "PresentMonService", "pathReadable": False, "nonCaptureIdentity": "registered_service"}])

    def test_a_service_registered_under_another_pid_does_not_excuse_a_process(self) -> None:
        # still live, and (r2) with no positive identity it is a blocker for the harness sessions too: nothing is swept
        code, sweep, d, out = self.run_start("service-other-pid", others=(self.SERVICE_UNREADABLE,), services=((7002, "PresentMonService"),))
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["livePresentMonProcessIds"], [7001])
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_a_live_pinned_capture_beside_the_service_still_skips_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("service-and-capture", live_pids=(4242,), others=(self.SERVICE,), services=self.SERVICE_ROW)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertFalse(sweep["ran"])
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual(sweep["livePresentMonProcessIds"], [4242], "only the pinned capture counts as live")
        self.assertEqual(sweep["excludedPresentMonProcesses"], [{"name": "PresentMonService", "pid": 7001, "service": "PresentMonService", "pathReadable": True, "nonCaptureIdentity": "registered_service"}])

    def test_a_pinned_capture_that_appears_mid_sweep_still_stops_it_with_the_service_running(self) -> None:
        code, sweep, d, out = self.run_start("service-mid-sweep", live_after_terminate_of="PresentMon", others=(self.SERVICE,), services=self.SERVICE_ROW)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["PresentMon"])
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-old-killed-job:presentmon_terminate")
        self.assertEqual(sweep["livePresentMonProcessIds"], [5151])

    # --- sol's repro: the Path getter throws access denied (or is null), the process is not a registered service -> live, a recorded reason, and the DEFAULT session is never swept under it.
    # BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1 (Bachelor, 2026-10-27): this is the real Bachelor shape (Intel's PresentMonService, a child of IntelGraphicsSoftware.Service.exe, is no registered
    # service and its path is unreadable to the agent), so it skipped the WHOLE sweep on every leg; an agent tree-kill at 20:06:20Z then left MLVAttr3-...-150416 running and every later capture
    # wrote no CSV. r2 (Dot advisory on #707): it is let out of the harness_sessions blockers only on POSITIVE identity -- image PresentMonService AND parent IntelGraphicsSoftware.Service.exe
    # (Win32_Process) -- so its MLVAttr3-* orphans are swept (scope harness_sessions) and the default session is left and recorded as deferred.
    def test_h1_the_intel_presentmonservice_sweeps_the_harness_orphan_and_defers_the_default_session(self) -> None:
        code, sweep, d, out = self.run_start("h1-intel-child", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-old-killed-job"], "the r1b repair: the 16-of-16 missing-CSV orphan is swept")
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "and logman stop is not used either")
        self.assertTrue(sweep["ran"], sweep)
        self.assertIsNone(sweep["error"])
        self.assertIsNone(sweep["skippedReason"])
        self.assertEqual(sweep["scope"], "harness_sessions")
        self.assertEqual(sweep["listed"], ["MLVAttr3-old-killed-job"])
        self.assertEqual(sweep["deferred"], ["PresentMon"])
        self.assertEqual(sweep["remaining"], [])
        self.assertEqual(sweep["livePresentMonProcessIds"], [7001])
        self.assertEqual(sweep["excludedPresentMonProcesses"], [])
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1, "the capture itself still starts")
        trace = (d / "trace.log").read_text(encoding="utf-8")
        self.assertIn("scope=harness_sessions", trace)
        self.assertIn("deferred=PresentMon", trace)

    def test_h1_the_identity_evidence_is_recorded_in_the_snapshot_detail(self) -> None:
        _code, sweep, d, _out = self.run_start("h1-evidence", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(sweep["livePresentMonProcesses"], [self.INTEL_DETAIL])
        self.assertIn("identified=PresentMonService:7001:intel_graphics_presentmonservice:IntelGraphicsSoftware.Service.exe", (d / "trace.log").read_text(encoding="utf-8"))

    def test_h1_a_null_path_intel_child_is_identified_too(self) -> None:
        code, sweep, d, out = self.run_start("h1-null-path", others=((7001, "PresentMonService", None),), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-old-killed-job"])
        self.assertEqual(sweep["deferred"], ["PresentMon"])
        self.assertFalse(sweep["livePresentMonProcesses"][0]["pathReadable"])

    def test_h2_a_registered_service_presentmon_is_unchanged(self) -> None:
        # the registered-service arm (UM-SWEEP-OWNER-PRESENTMONSERVICE-1) is not live at all: scope all, the default session and the orphan both go, and no parent is read for it
        code, sweep, d, out = self.run_start("h2-registered", others=(self.SERVICE_UNREADABLE,), services=self.SERVICE_ROW, process_lookup_fails=True)
        self.assertEqual(code, 0, out)
        self.assertEqual((sweep["scope"], sweep["skippedReason"], sweep["error"]), ("all", None, None))
        self.assertEqual(self.terminated_names(self.calls(d)), ["PresentMon", "MLVAttr3-old-killed-job"])
        self.assertEqual([(r["name"], r["pid"], r["service"], r["pathReadable"]) for r in sweep["excludedPresentMonProcesses"]], [("PresentMonService", 7001, "PresentMonService", False)])

    def test_h2_the_registered_service_record_names_its_identity(self) -> None:
        _code, sweep, _d, _out = self.run_start("h2-identity", others=(self.SERVICE_UNREADABLE,), services=self.SERVICE_ROW)
        self.assertEqual(sweep["excludedPresentMonProcesses"], [{"name": "PresentMonService", "pid": 7001, "service": "PresentMonService", "pathReadable": False, "nonCaptureIdentity": "registered_service"}])

    def h3(self, name: str, others: tuple = (), **kw) -> tuple[dict, Path]:
        code, sweep, d, out = self.run_start(name, others=others or (self.SERVICE_UNREADABLE,), **kw)
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"], sweep)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive", "no positive identity: a blocker, nothing is swept")
        self.assertIsNone(sweep["error"], "a refused identity is no sweep error: the process is simply a blocker")
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1, "the capture itself still starts")
        self.assertIsNone(sweep["livePresentMonProcesses"][0].get("nonCaptureIdentity"))
        return sweep["livePresentMonProcesses"][0], d

    def test_h3_a_presentmonservice_under_another_parent_is_a_blocker(self) -> None:
        detail, _d = self.h3("h3-other-parent", processes=((7001, "PresentMonService", 901, 10), (901, "explorer.exe", 4, 5)))
        # adversary A5: the refusal says why
        self.assertEqual((detail.get("parentName"), detail.get("parentPid"), detail.get("identityError")), ("explorer.exe", 901, "parent_not_intel_graphics_service"))

    def test_a1_a_parent_started_after_the_child_across_an_offset_change_is_no_evidence(self) -> None:
        # adversary A1's input: the child started 06:55Z (01:55-05:00, daylight), its parent exited, and pid 900 now belongs to an Intel service started 07:10Z (01:10-06:00, standard). On the
        # wall clock the replacement parent reads EARLIER than the child; as instants it is later, so it is no evidence
        detail, _d = self.h3("a1-offset-change", processes=((7001, "PresentMonService", 900, "2025-11-02T01:55:00-05:00"), (900, "IntelGraphicsSoftware.Service.exe", 4, "2025-11-02T01:10:00-06:00")))
        self.assertEqual(detail.get("identityError"), "parent_started_after_child")

    def test_a1_the_cim_shape_a_local_datetime_is_compared_as_an_instant(self) -> None:
        # the real Win32_Process CreationDate is a LOCAL DateTime (the same instants converted to the host's zone). On a host whose zone leaves daylight time at 2025-11-02T07:00Z (US Central,
        # the venues' zone) the parent's wall clock reads 01:10 and the child's 01:55, so a wall-clock compare accepts the reused pid; on a UTC host the wall clocks already agree with the instants
        detail, _d = self.h3("a1-local", processes=((7001, "PresentMonService", 900, "local:2025-11-02T06:55:00Z"), (900, "IntelGraphicsSoftware.Service.exe", 4, "local:2025-11-02T07:10:00Z")))
        self.assertEqual(detail.get("identityError"), "parent_started_after_child")

    def test_a1_the_same_offsets_in_the_right_order_still_identify_the_intel_child(self) -> None:
        code, sweep, d, out = self.run_start("a1-offset-ok", others=(self.SERVICE_UNREADABLE,), processes=((7001, "PresentMonService", 900, "2025-11-02T01:10:00-06:00"), (900, "IntelGraphicsSoftware.Service.exe", 4, "2025-11-02T01:55:00-05:00")))
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["livePresentMonProcesses"][0]["nonCaptureIdentity"], "intel_graphics_presentmonservice", sweep)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-old-killed-job"])
    def test_h3_a_presentmonservice_whose_parent_read_throws_is_a_blocker_with_the_reason(self) -> None:
        detail, _d = self.h3("h3-read-throws", processes=self.INTEL_TREE, process_lookup_fails=True)
        self.assertIn("parent_read_failed", str(detail.get("identityError")))
        self.assertIn("stub Win32_Process failure", str(detail.get("identityError")))

    def test_h3_a_presentmonservice_with_no_process_row_is_a_blocker(self) -> None:
        detail, _d = self.h3("h3-no-row")
        self.assertEqual(detail.get("identityError"), "process_row_count=0")

    def test_h3_a_presentmonservice_whose_parent_is_gone_is_a_blocker(self) -> None:
        detail, _d = self.h3("h3-parent-gone", processes=((7001, "PresentMonService", 900, 10),))
        self.assertEqual((detail.get("parentPid"), detail.get("identityError")), (900, "parent_row_count=0"))

    def test_h3_a_parent_pid_reused_after_the_child_started_is_no_evidence(self) -> None:
        detail, _d = self.h3("h3-pid-reuse", processes=((7001, "PresentMonService", 900, 10), (900, "IntelGraphicsSoftware.Service.exe", 4, 20)))
        self.assertEqual((detail.get("parentName"), detail.get("identityError")), ("IntelGraphicsSoftware.Service.exe", "parent_started_after_child"))

    def test_h3_an_unreadable_creation_date_is_no_evidence(self) -> None:
        detail, _d = self.h3("h3-no-date", processes=((7001, "PresentMonService", 900, None), (900, "IntelGraphicsSoftware.Service.exe", 4, 5)))
        self.assertEqual(detail.get("identityError"), "creation_date_unreadable")

    def test_h3_only_the_exact_presentmonservice_name_can_carry_the_intel_identity(self) -> None:
        # the same Intel parent is no identity for any other image name
        code, sweep, d, out = self.run_start("h3-other-name", others=((7001, "PresentMonServiceX", UNREADABLE),), processes=((7001, "PresentMonServiceX", 900, 10), (900, "IntelGraphicsSoftware.Service.exe", 4, 5)))
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        detail = sweep["livePresentMonProcesses"][0]
        self.assertEqual((detail.get("nonCaptureIdentity"), detail.get("parentName")), (None, None), "no parent is read for another name")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    # --- r7 (r6 adversary A1 on 836a3d61, Dot 54d909b1): the name gates compare ordinally. PowerShell's -ieq/-ine is culture-sensitive and ignores U+00AD, so a soft-hyphen lookalike of
    # PresentMonService under the Intel parent (or the real child under a soft-hyphen lookalike parent) got the Intel identity and its live MLVAttr3-* session was terminated.
    SHY_CHILD = "PresentMonSer­vice"

    def test_r7_a1_a_soft_hyphen_presentmonservice_lookalike_is_no_intel_child(self) -> None:
        detail, _d = self.h3("r7-a1-shy-child", others=((7001, self.SHY_CHILD, UNREADABLE),), processes=((7001, self.SHY_CHILD, 900, 10), (900, "IntelGraphicsSoftware.Service.exe", 4, 5)))
        # (the record crosses the console code page, where U+00AD may read back as '-': the identity outcome is what is asserted)
        self.assertEqual((detail.get("pid"), detail.get("parentName"), detail.get("identityError")), (7001, None, None), "no parent is read for another name")

    def test_r7_a1_a_soft_hyphen_intel_parent_lookalike_gives_no_identity(self) -> None:
        detail, _d = self.h3("r7-a1-shy-parent", processes=((7001, "PresentMonService", 900, 10), (900, "IntelGraphicsSoftware.Ser­vice.exe", 4, 5)))
        self.assertEqual((detail.get("parentPid"), detail.get("identityError")), (900, "parent_not_intel_graphics_service"))

    def test_r7_a1_a_process_row_whose_name_differs_only_by_a_soft_hyphen_is_another_process(self) -> None:
        detail, _d = self.h3("r7-a1-shy-row", processes=((7001, self.SHY_CHILD, 900, 10), (900, "IntelGraphicsSoftware.Service.exe", 4, 5)))
        self.assertEqual(detail.get("identityError"), "process_row_name_changed")

    def test_r7_b_a1_a_creation_stamp_after_now_is_no_order_evidence(self) -> None:
        # adversary A1 on 0805902c: the child started 10:01Z, the clock stepped back, and an unrelated Intel service reused the parent pid at 09:01Z -- it reads earlier than the child. The
        # child's stamp is later than now (the step is visible), so the order is no evidence (the stamps are set in the future here to stand for "now is before the child's stamp")
        detail, _d = self.h3("r7-b-a1-clock-step", processes=((7001, "PresentMonService", 900, "2099-01-01T10:01:00Z"), (900, "IntelGraphicsSoftware.Service.exe", 4, "2099-01-01T09:01:00Z")))
        self.assertEqual((detail.get("parentPid"), detail.get("identityError")), (900, "creation_instant_after_now"))

    def test_r7_a1_control_the_exact_pair_is_still_recognised(self) -> None:
        code, sweep, d, out = self.run_start("r7-a1-control", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["livePresentMonProcesses"], [self.INTEL_DETAIL])
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-old-killed-job"])

    # --- r8 (r7 adversary A1 on 6d30ac14, hub ruling): the Intel parent identity needs PROVEN order -- both stamps strictly before the sweep's own start, no step seen during the sweep,
    # the parent strictly earlier. On 6d30ac14 a child stamped during the sweep (not later than now) under an older reused Intel pid got the identity and the sweep ran harness_sessions.
    def test_r8_a1_a_child_stamped_during_the_sweep_under_an_older_intel_pid_is_no_identity(self) -> None:
        detail, _d = self.h3("r8-a1-child-during-sweep", processes=((7001, "PresentMonService", 900, LATE), (900, "IntelGraphicsSoftware.Service.exe", 4, 5)))
        self.assertEqual((detail.get("parentPid"), detail.get("identityError")), (900, "creation_instant_not_before_sweep_start"))

    def test_r8_a1_a_parent_stamped_with_the_child_is_no_order_evidence(self) -> None:
        detail, _d = self.h3("r8-a1-equal-stamps", processes=((7001, "PresentMonService", 900, 10), (900, "IntelGraphicsSoftware.Service.exe", 4, 10)))
        self.assertEqual(detail.get("identityError"), "parent_started_with_child")

    def test_r8_a1_a_clock_that_stepped_back_during_the_sweep_is_no_order_evidence(self) -> None:
        # the sweep's recorded start reads later than now: the clock stepped back since the sweep began (a start an hour ahead stands for the step)
        mutated = mutate(TEMPLATE, "$script:presentMonSweepStartUtc = (Get-Date).ToUniversalTime()", "$script:presentMonSweepStartUtc = (Get-Date).ToUniversalTime().AddHours(1)")
        detail, _d = self.h3("r8-a1-step-during-sweep", processes=self.INTEL_TREE, text=mutated)
        self.assertEqual(detail.get("identityError"), "clock_stepped_back_during_sweep")

    def test_r8_a1_an_unrecorded_sweep_start_is_no_proof(self) -> None:
        mutated = mutate(TEMPLATE, "$script:presentMonSweepStartUtc = (Get-Date).ToUniversalTime()", "$script:presentMonSweepStartUtc = $null")
        detail, _d = self.h3("r8-a1-no-sweep-start", processes=self.INTEL_TREE, text=mutated)
        self.assertEqual(detail.get("identityError"), "sweep_start_unknown")

    def test_r8_ci_a_probe_whose_pid_is_a_fixture_pid_is_run_again_never_judged(self) -> None:
        # hosted shard 6/8 on 6d30ac14: the probe's $PID was 6200, so the job skipped the unidentified capture as itself and swept. A collision is now detected before anything runs;
        # one that never clears (forced here) fails the harness loudly instead of returning a verdict
        with self.assertRaisesRegex(AssertionError, "equalled a fixture pid on every one of 5 attempts"):
            self.run_start("r8-ci-pid-collision", others=(self.SERVICE_UNREADABLE, self.UNIDENTIFIED), processes=self.INTEL_TREE, extra_guard_pids=("$PID",))

    # --- r2 regressions (Dot advisory on #707, hub-confirmed on cd2a518d): a second harness's live PresentMon-custom must stop the harness_sessions sweep at every one of its three gates
    def test_r1_a_live_presentmon_custom_with_an_unreadable_path_refuses_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("r1-custom-unreadable", others=(self.CUSTOM_UNREADABLE,))
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"], sweep)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive", "as on base 038ba335")
        self.assertEqual(sweep["livePresentMonProcessIds"], [6100])
        self.assertEqual(self.terminated_names(self.calls(d)), [], "the other harness's live MLVAttr3-* capture is never terminated")
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")

    def test_r1_a_live_presentmon_custom_with_a_readable_path_refuses_the_sweep(self) -> None:
        # the realistic form: the other harness runs under the same agent account, so its path IS readable; a readable path alone was an exclusion before r2 (scope all swept its session)
        code, sweep, d, out = self.run_start("r1-custom-readable", others=(self.CUSTOM_READABLE,))
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"], sweep)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual(sweep["excludedPresentMonProcesses"], [])
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_r1_a_presentmon_custom_beside_the_intel_child_still_refuses_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("r1-custom-beside-intel", others=(self.SERVICE_UNREADABLE, self.CUSTOM_UNREADABLE), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_r2_a_presentmon_custom_that_appears_before_a_terminate_aborts_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("r2-custom-mid-terminate", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), live_after_terminate_of="MLVAttr3-killed-a",
                                             go_live_as=self.CUSTOM_UNREADABLE, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-killed-a"], "the other harness's session is never terminated")
        self.assertEqual(sweep["abortedReason"], "presentmon_process_started_during_sweep")
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-other-harness-live:presentmon_terminate")
        self.assertEqual(sweep["livePresentMonProcessIds"], [6100])
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")

    def test_r3_a_presentmon_custom_that_appears_before_a_logman_stop_aborts_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("r3-custom-before-stop", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), helper_works=False,
                                             live_after_terminate_of="MLVAttr3-other-harness-live", go_live_as=self.CUSTOM_UNREADABLE, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "logman stop is never issued under the other harness's live capture")
        self.assertEqual(sweep["abortedReason"], "presentmon_process_started_during_sweep")
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-killed-a:logman_stop")
        self.assertEqual(sweep["remaining"], ["MLVAttr3-killed-a", "MLVAttr3-other-harness-live"])

    def test_mutation_a_name_filter_on_the_blockers_lets_the_sweep_stop_a_live_custom_capture_again(self) -> None:
        # the cd2a518d filter, restored: only capture-image names block -> Dot's repro
        mutated = mutate(TEMPLATE, "return @(@($Snapshot.live) | Where-Object { $identified -notcontains [int]$_ } | ForEach-Object { [int]$_ })",
                         "return @(@($Snapshot.liveDetail) | Where-Object { ([string]$_.name) -imatch '^PresentMon([-_.]?(\\d|x64|x86|console|capture|cli)|$)' } | ForEach-Object { [int]$_.pid })")
        _code, sweep, d, _out = self.run_start("mut-name-filter", others=(self.CUSTOM_UNREADABLE,), text=mutated)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-old-killed-job"], "the mutation terminates the other harness's live session")

    def test_mutation_without_the_parent_name_check_any_parent_identifies_the_service(self) -> None:
        mutated = mutate(TEMPLATE, "if (Test-PresentMonIdentityText $result.parentName 'IntelGraphicsSoftware.Service.exe') {", "if ($true) {")
        _code, sweep, _d, _out = self.run_start("mut-parent-name", others=(self.SERVICE_UNREADABLE,), processes=((7001, "PresentMonService", 901, 10), (901, "explorer.exe", 4, 5)), text=mutated)
        self.assertTrue(sweep["ran"], "the mutation lets a PresentMonService under any parent out of the blockers")

    def test_mutation_without_the_name_check_any_image_under_the_intel_parent_is_identified(self) -> None:
        mutated = mutate(TEMPLATE, "if (-not (Test-PresentMonIdentityText $Name 'PresentMonService')) { return $result }", "")
        _code, sweep, _d, _out = self.run_start("mut-child-name", others=((7001, "PresentMonServiceX", UNREADABLE),), processes=((7001, "PresentMonServiceX", 900, 10), (900, "IntelGraphicsSoftware.Service.exe", 4, 5)), text=mutated)
        self.assertTrue(sweep["ran"])

    def test_mutation_without_the_creation_order_check_a_reused_parent_pid_identifies_the_service(self) -> None:
        mutated = mutate(TEMPLATE, "if ($instants[1] -gt $instants[0]) {", "if ($false) {")
        _code, sweep, _d, _out = self.run_start("mut-creation", others=(self.SERVICE_UNREADABLE,), processes=((7001, "PresentMonService", 900, 10), (900, "IntelGraphicsSoftware.Service.exe", 4, 20)), text=mutated)
        self.assertTrue(sweep["ran"])

    def test_mutation_a_parent_read_failure_read_as_identity_is_not_fail_closed(self) -> None:
        mutated = mutate(TEMPLATE, "        $result['nonCaptureIdentity'] = $null\n        $result['identityError'] = 'parent_read_failed: ' + $_.Exception.Message",
                         "        $result['nonCaptureIdentity'] = 'intel_graphics_presentmonservice'\n        $result['identityError'] = 'parent_read_failed: ' + $_.Exception.Message")
        _code, sweep, _d, _out = self.run_start("mut-read-open", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, process_lookup_fails=True, text=mutated)
        self.assertTrue(sweep["ran"], "the mutation sweeps on a parent it could not read")

    # --- r2 item 3 (Dot's improvement on #707): newlyListed is what the FULL initial listing lacked
    def test_item3_a_deferred_default_session_is_never_reported_as_newly_listed(self) -> None:
        _code, sweep, _d, _out = self.run_start("item3-deferred-not-new", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(sweep["deferred"], ["PresentMon"])
        self.assertEqual(sweep["newlyListed"], [], "the default session was in the first listing: it is not new")

    def test_item3_a_session_that_really_appeared_is_still_newly_listed_in_harness_scope(self) -> None:
        _code, sweep, d, _out = self.run_start("item3-really-new", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, extra_from_query=2)
        self.assertEqual(sweep["newlyListed"], ["MLVAttr3-another-live-job"])
        self.assertNotIn("MLVAttr3-another-live-job", self.terminated_names(self.calls(d)))

    def test_mutation_newly_listed_against_the_filtered_list_reports_the_deferred_session_again(self) -> None:
        mutated = mutate(TEMPLATE, "$record['newlyListed'] = @($finalNames | Where-Object { $finalName = [string]$_; @($initialNames | Where-Object { Test-PresentMonIdentityText ([string]$_) $finalName }).Count -eq 0 })", "$record['newlyListed'] = @($finalNames | Where-Object { $listed -notcontains $_ })")
        _code, sweep, _d, _out = self.run_start("mut-newly", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, text=mutated)
        self.assertEqual(sweep["newlyListed"], ["PresentMon"])

    # --- r3 regressions (sol B2 on 2519ce4f, Dot advisory, hub-confirmed): -PresentMonName accepts any <name>.exe, so a second harness's LIVE capture can run as capture.exe. Beside the
    # identified Intel service the r2 scope was harness_sessions and the PresentMon*-only enumeration never saw it: its live MLVAttr3-* session was terminated (base 038ba335 skipped instead).
    OTHER_SESSIONS = ("PresentMon", "MLVAttr3-old-killed-job", "MLVAttr3-other-harness-live")
    CAPTURE = (6100, "capture", "C:\\other-harness\\cache\\capture.exe")
    CAPTURE_CMD = ('"C:\\other-harness\\cache\\capture.exe" --process_name MLVApp.exe --output_file C:\\other-harness\\out\\presentmon.csv --timed 60 --terminate_after_timed '
                   '--session_name MLVAttr3-other-harness-live --stop_existing_session --no_console_stats')

    def assert_nothing_destructive(self, d: Path) -> None:
        self.assertEqual(self.terminated_names(self.calls(d)), [], "the other harness's live MLVAttr3-* capture is never terminated")
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "and logman stop is never issued")
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1, "the capture itself still starts")

    def test_r3_r1_a_renamed_capture_beside_the_intel_service_refuses_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("r3-r1-renamed-beside-intel", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, self.CAPTURE), processes=self.INTEL_TREE,
                                             command_lines=((6100, self.CAPTURE_CMD),))
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"], sweep)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive", "as on base 038ba335: no harness_sessions scope")
        self.assertIsNone(sweep["scope"])
        self.assertIn(6100, sweep["livePresentMonProcessIds"])
        self.assertEqual({r["pid"]: r["reason"] for r in sweep["livePresentMonProcesses"]}[6100], "capture_session_command_line")
        self.assert_nothing_destructive(d)

    def test_r3_r1_a_renamed_capture_whose_command_line_is_unreadable_is_found_by_its_image_hash(self) -> None:
        # the same capture, its command line unreadable (no row): a copy of the pinned binary under another name and path is found by the pinned SHA-256
        image = self.stmp / "r3-r1-hash-other-harness" / "capture.exe"
        code, sweep, d, out = self.run_start("r3-r1-hash", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, (6100, "capture", str(image))), processes=self.INTEL_TREE,
                                             presentmon_sha="PINNED", pinned_copies=(image,))
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual({r["pid"]: r["reason"] for r in sweep["livePresentMonProcesses"]}[6100], "pinned_image_sha256")
        self.assertEqual(sweep["unreadableCommandLineCount"], 2, "the Intel child and the capture had no readable command line; recorded, neither a blocker by that alone")
        self.assert_nothing_destructive(d)

    def test_r3_r1_a_capture_under_the_configured_name_is_live_whatever_its_prefix(self) -> None:
        # this harness configured with -PresentMonName capture.exe (here a .cmd stub): its own pinned image never matched PresentMon* and was invisible too
        code, sweep, d, out = self.run_start("r3-r1-configured", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, (6101, "capture", UNREADABLE)), processes=self.INTEL_TREE,
                                             pm_name="capture.cmd")
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual({r["pid"]: r["reason"] for r in sweep["livePresentMonProcesses"]}[6101], "pinned_image_name")
        self.assert_nothing_destructive(d)

    def test_r3_r1_a_single_dash_session_name_argument_is_a_candidate_too(self) -> None:
        code, sweep, d, out = self.run_start("r3-r1-single-dash", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, (6102, "pm", "C:\\x\\pm.exe")), processes=self.INTEL_TREE,
                                             command_lines=((6102, "pm.exe -session_name OtherCapture -process_name MLVApp.exe"),))
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assert_nothing_destructive(d)

    def test_r3_r1_the_sweeping_job_itself_is_never_a_candidate(self) -> None:
        # the job's own process ($PID) owns no ETW session; were it a candidate, a job whose command line names its session would never sweep
        code, sweep, d, out = self.run_start("r3-r1-self", others=(self.SERVICE_UNREADABLE, ("$PID", "pwsh", "C:\\pwsh\\pwsh.exe")), processes=self.INTEL_TREE,
                                             command_lines=(("$PID", "pwsh -File job.ps1 MLVAttr3-the-new-job"),))
        self.assertEqual(code, 0, out)
        self.assertTrue(sweep["ran"], sweep)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-old-killed-job"])

    def test_r3_r2_a_renamed_capture_that_appears_before_a_terminate_aborts_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("r3-r2-renamed-mid-terminate", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), live_after_terminate_of="MLVAttr3-killed-a",
                                             go_live_as=self.CAPTURE, go_live_command_line=self.CAPTURE_CMD, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-killed-a"], "the other harness's session is never terminated")
        self.assertEqual(sweep["abortedReason"], "presentmon_process_started_during_sweep")
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-other-harness-live:presentmon_terminate")
        self.assertEqual(sweep["livePresentMonProcessIds"], [6100])
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")

    def test_r3_r3_a_renamed_capture_that_appears_before_a_logman_stop_aborts_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("r3-r3-renamed-before-stop", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), helper_works=False,
                                             live_after_terminate_of="MLVAttr3-other-harness-live", go_live_as=self.CAPTURE, go_live_command_line=self.CAPTURE_CMD,
                                             others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "logman stop is never issued under the other harness's live capture")
        self.assertEqual(sweep["abortedReason"], "presentmon_process_started_during_sweep")
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-killed-a:logman_stop")
        self.assertEqual(sweep["remaining"], ["MLVAttr3-killed-a", "MLVAttr3-other-harness-live"])

    def test_r3_r4_a_command_line_query_that_fails_is_a_typed_fail_closed_skip(self) -> None:
        for label, others, processes in (("beside-intel", (self.SERVICE_UNREADABLE,), self.INTEL_TREE), ("no-presentmon", (), ())):
            code, sweep, d, out = self.run_start(f"r3-r4-{label}", others=others, processes=processes, command_line_query_fails_from=1)
            self.assertEqual(code, 0, out)
            self.assertFalse(sweep["ran"], (label, sweep))
            self.assertEqual(sweep["skippedReason"], "capture_owner_command_lines_unreadable", label)
            self.assertIsNone(sweep["scope"], "no scope is chosen, harness_sessions least of all")
            self.assertIn("stub Win32_Process command-line query failure", sweep["commandLineError"], label)
            self.assert_nothing_destructive(d)

    def test_r3_r4_a_command_line_query_that_fails_on_a_recheck_stops_the_sweep_with_a_typed_error(self) -> None:
        # queries: 1 the scope choice, 2 the post-listing recheck, 3 the recheck before the first terminate -- it fails there
        code, sweep, d, out = self.run_start("r3-r4-recheck", sessions=("MLVAttr3-killed-a", "MLVAttr3-killed-b"), others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE,
                                             command_line_query_fails_from=3)
        self.assertEqual(code, 0, out)
        self.assertIn("capture_owner_command_lines_unreadable", str(sweep["error"]))
        self.assert_nothing_destructive(d)

    def test_r3_the_intel_service_alone_still_sweeps_with_readable_command_lines(self) -> None:
        # the healthy control with the command-line route active: the Intel child's own command line names no session
        code, sweep, d, out = self.run_start("r3-intel-readable", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE,
                                             command_lines=((7001, "\"C:\\Program Files\\Intel\\PresentMonService.exe\""),))
        self.assertEqual(code, 0, out)
        self.assertEqual((sweep["scope"], sweep["deferred"], sweep["unreadableCommandLineCount"]), ("harness_sessions", ["PresentMon"], 0))
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-old-killed-job"])

    # --- r4 regressions (Dot advisory on a79a5a89, hub-confirmed): a process whose path is unreadable AND whose command line reads empty, under a name no route matches, was dropped with
    # no record. Beside the identified Intel service the scope was harness_sessions and the sweep could terminate that capture's live MLVAttr3-* session (base 038ba335 skipped).
    UNIDENTIFIED = (6200, "capture", UNREADABLE)

    def assert_refused_unidentified(self, sweep: dict, d: Path, label: str = "") -> None:
        self.assertFalse(sweep["ran"], (label, sweep))
        self.assertEqual(sweep["skippedReason"], "capture_owner_unidentified", (label, sweep))
        self.assertIsNone(sweep["scope"], "no harness_sessions scope")
        self.assertEqual(sweep["unidentifiedCaptureOwnerIds"], [6200], label)
        self.assert_nothing_destructive(d)

    def test_r4_u1_an_unidentified_capture_beside_the_intel_service_refuses_the_harness_scope(self) -> None:
        # whatever session the capture or the job runs in: a session is no evidence (r4 adversary A2: session 0 beside a job in session 1 is the case that was swept on 87f6b16c)
        for label, job_session, capture_session in (("same-session", 1, 1), ("job-session-unknown", None, 0), ("job-in-session-0", 0, 0), ("other-interactive-session", 1, 2),
                                                    ("a2-session-0-beside-job-session-1", 1, 0)):
            code, sweep, d, out = self.run_start(f"r4-u1-{label}", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, self.UNIDENTIFIED), processes=self.INTEL_TREE,
                                                 job_session=job_session, session_ids={6200: capture_session})
            self.assertEqual(code, 0, out)
            self.assert_refused_unidentified(sweep, d, label)
            self.assertEqual([(u["pid"], u["name"], u["sessionId"]) for u in sweep["unidentifiedCaptureOwners"]], [(6200, "capture", capture_session)], label)
            trace = (d / "trace.log").read_text(encoding="utf-8")
            self.assertIn("skipped=capture_owner_unidentified", trace, label)
            self.assertIn("unidentifiedBlocking=6200", trace, label)

    def test_r4_u2_an_unidentified_capture_that_appears_before_a_terminate_aborts_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("r4-u2-mid-terminate", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), live_after_terminate_of="MLVAttr3-killed-a",
                                             go_live_as=self.UNIDENTIFIED, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, job_session=1, session_ids={6200: 1})
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-killed-a"], "the unidentified capture's session is never terminated")
        self.assertEqual(sweep["abortedReason"], "capture_owner_unidentified")
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-other-harness-live:presentmon_terminate")
        self.assertEqual(sweep["unidentifiedCaptureOwnerIds"], [6200])
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "no logman stop after an abort")
        self.assertEqual(sweep["remaining"], ["MLVAttr3-other-harness-live"])

    def test_r4_u3_an_unidentified_capture_that_appears_before_a_logman_stop_aborts_the_sweep(self) -> None:
        code, sweep, d, out = self.run_start("r4-u3-before-stop", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), helper_works=False,
                                             live_after_terminate_of="MLVAttr3-other-harness-live", go_live_as=self.UNIDENTIFIED, others=(self.SERVICE_UNREADABLE,),
                                             processes=self.INTEL_TREE, job_session=1, session_ids={6200: 1})
        self.assertEqual(code, 0, out)
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "logman stop is never issued under the unidentified capture")
        self.assertEqual(sweep["abortedReason"], "capture_owner_unidentified")
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-killed-a:logman_stop")
        self.assertEqual(sweep["remaining"], ["MLVAttr3-killed-a", "MLVAttr3-other-harness-live"])

    def test_r4_u4_a_session_probe_that_fails_is_no_evidence(self) -> None:
        # the capture's own session unreadable (getter throws, or a null value), or the JOB's session unreadable while the capture reads session 0: fail closed, never a made-up session
        for label, job_session, capture_session in (("capture-getter-throws", 1, SESSION_THROWS), ("capture-session-null", 1, None), ("job-getter-throws", SESSION_THROWS, 0)):
            code, sweep, d, out = self.run_start(f"r4-u4-{label}", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, self.UNIDENTIFIED), processes=self.INTEL_TREE,
                                                 job_session=job_session, session_ids={6200: capture_session})
            self.assertEqual(code, 0, out)
            self.assert_refused_unidentified(sweep, d, label)
            owner = sweep["unidentifiedCaptureOwners"][0]
            if label == "job-getter-throws":
                self.assertEqual(sweep["unidentifiedNonOwnership"]["jobSessionError"], "session_id_unreadable", label)
            else:
                self.assertIsNone(owner["sessionId"], label)
                self.assertEqual(owner["sessionError"], "session_id_unreadable", label)

    def test_r4_a1_a_readable_path_with_no_command_line_and_no_route_is_unidentified_too(self) -> None:
        # r4 adversary A1 on 87f6b16c: a renamed copy that is NOT the pinned binary (another length, so no hash match) has a readable path; with no command line nothing names it
        code, sweep, d, out = self.run_start("r4-a1-readable", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, (6200, "capture", "C:\\other-harness\\cache\\capture.exe")),
                                             processes=self.INTEL_TREE, job_session=1, session_ids={6200: 1})
        self.assertEqual(code, 0, out)
        self.assert_refused_unidentified(sweep, d)
        self.assertTrue(sweep["unidentifiedCaptureOwners"][0]["pathReadable"])

    def test_r4_a1b_a_reused_pids_stale_command_line_is_no_identity(self) -> None:
        # r4 adversary A1 on 9ebee964: the command-line query read explorer's row for pid 6100; before the enumeration the pid was reused by a renamed capture
        code, sweep, d, out = self.run_start("r4-a1b-reused-pid", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, (6200, "capture", "C:\\other-harness\\cache\\capture.exe")),
                                             processes=self.INTEL_TREE, command_lines=((6200, "C:\\Windows\\explorer.exe /factory"),), command_line_names={6200: "explorer.exe"})
        self.assertEqual(code, 0, out)
        self.assert_refused_unidentified(sweep, d)

    def test_mutation_a_command_line_used_for_any_process_under_its_pid_sweeps_the_reused_pid_again(self) -> None:
        mutated = mutate(TEMPLATE, "if ($commandLines.ContainsKey($candidateId) -and (Test-PresentMonIdentityText ([string]$commandLines[$candidateId].name -replace '\\.exe$', '') $candidateName) -and $null -ne $started -and $null -ne $commandLines[$candidateId].created -and $commandLines[$candidateId].created -eq $started -and $started -eq $startedAfterPath) {",
                         "if ($commandLines.ContainsKey($candidateId)) {")
        _code, sweep, d, _out = self.run_start("mut-r4-a1b", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, (6200, "capture", "C:\\other-harness\\cache\\capture.exe")),
                                               processes=self.INTEL_TREE, command_lines=((6200, "C:\\Windows\\explorer.exe /factory"),), command_line_names={6200: "explorer.exe"}, text=mutated)
        self.assertIn("MLVAttr3-other-harness-live", self.terminated_names(self.calls(d)))

    # --- r5 (sol B1 on 2c226cd8; folds ATTR-CUDA-PRESENTMON-SAME-NAME-PID-GENERATION-1): the command-line query read capture.exe's row for pid 6200 (created 00:01Z); that capture exited
    # and a LATER capture.exe took pid 6200 (StartTime 00:20Z) owning MLVAttr3-other-harness-live. The name matched, so the stale `capture.exe --help` (no session named) counted as the new
    # process's: no candidate, no hold, and the sweep terminated (or logman-stopped) the other harness's live session. Identity is (pid, creation instant) now.
    REUSED = (6200, "capture", UNREADABLE)
    REUSED_CMD = "capture.exe --help"
    REUSED_STAMPS = {"start_times": {6200: "2026-10-28T00:20:00Z"}, "cim_created": {6200: "2026-10-28T00:01:00Z"}}

    def test_r5_b1_scope_choice_a_same_name_reused_pid_is_no_identity(self) -> None:
        code, sweep, d, out = self.run_start("r5-b1-scope", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, self.REUSED), processes=self.INTEL_TREE,
                                             command_lines=((6200, self.REUSED_CMD),), job_session=1, session_ids={6200: 1}, **self.REUSED_STAMPS)
        self.assertEqual(code, 0, out)
        self.assert_refused_unidentified(sweep, d, "scope choice")
        self.assertEqual(sweep["unidentifiedCaptureOwners"][0]["startedUtc"], "2026-10-28T00:20:00.000000Z", "the instant read with the process is recorded")

    def test_r5_b1_post_listing_a_same_name_reused_pid_is_no_identity(self) -> None:
        code, sweep, d, out = self.run_start("r5-b1-post-listing", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE,
                                             go_live_as=self.REUSED, go_live_command_line=self.REUSED_CMD, go_live_from_snapshot=2, job_session=1, session_ids={6200: 1},
                                             **self.REUSED_STAMPS)
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["skippedReason"], "capture_owner_unidentified", sweep)
        self.assertEqual(sweep["unidentifiedCaptureOwnerIds"], [6200])
        self.assert_nothing_destructive(d)

    def test_r5_b1_pre_terminate_a_same_name_reused_pid_is_no_identity(self) -> None:
        # sol's repro verbatim: beside the identified Intel child, HEAD 2c226cd8 issued terminate:MLVAttr3-other-harness-live
        code, sweep, d, out = self.run_start("r5-b1-pre-terminate", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), live_after_terminate_of="MLVAttr3-killed-a",
                                             go_live_as=self.REUSED, go_live_command_line=self.REUSED_CMD, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE,
                                             job_session=1, session_ids={6200: 1}, **self.REUSED_STAMPS)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-killed-a"], "the other harness's live session is never terminated")
        self.assertEqual(sweep["abortedReason"], "capture_owner_unidentified")
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-other-harness-live:presentmon_terminate")
        self.assertEqual(sweep["unidentifiedCaptureOwnerIds"], [6200])
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")

    def test_r5_b1_pre_logman_stop_a_same_name_reused_pid_is_no_identity(self) -> None:
        # sol's fallback replay: HEAD 2c226cd8 also issued stop:MLVAttr3-other-harness-live
        code, sweep, d, out = self.run_start("r5-b1-pre-stop", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), helper_works=False,
                                             live_after_terminate_of="MLVAttr3-other-harness-live", go_live_as=self.REUSED, go_live_command_line=self.REUSED_CMD,
                                             others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, job_session=1, session_ids={6200: 1}, **self.REUSED_STAMPS)
        self.assertEqual(code, 0, out)
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "logman stop is never issued under the reused pid's live capture")
        self.assertEqual(sweep["abortedReason"], "capture_owner_unidentified")
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-killed-a:logman_stop")

    def test_r5_a1_a_pid_reused_between_the_two_start_time_reads_is_no_identity(self) -> None:
        # r5 adversary A1 on 5e3d8a4c: the row and the first StartTime are the old capture's (one instant), then it exits and a capture created later takes pid 6200 and owns the session.
        # Process.StartTime is cached by the object, so re-reading it from the same object saw the old instant again; the second read is a fresh Get-Process -Id now
        code, sweep, d, out = self.run_start("r5-a1-reread", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), live_after_terminate_of="MLVAttr3-killed-a",
                                             go_live_as=self.REUSED, go_live_command_line=self.REUSED_CMD, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE,
                                             job_session=1, session_ids={6200: 1}, reread_start_times={6200: "2026-10-28T00:20:00Z"})
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-killed-a"], "the replacement's live session is never terminated")
        self.assertEqual(sweep["abortedReason"], "capture_owner_unidentified")
        self.assertEqual(sweep["unidentifiedCaptureOwnerIds"], [6200])

    def test_r5_b1_an_unreadable_start_time_is_no_identity(self) -> None:
        # the command line's row is right, but the enumerated process's creation instant cannot be read: nothing binds the row to it
        code, sweep, d, out = self.run_start("r5-b1-start-unreadable", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, self.REUSED), processes=self.INTEL_TREE,
                                             command_lines=((6200, self.REUSED_CMD),), job_session=1, session_ids={6200: 1}, start_times={6200: None})
        self.assertEqual(code, 0, out)
        self.assert_refused_unidentified(sweep, d, "start time unreadable")

    def test_r5_b1_an_intel_child_whose_row_was_created_at_another_instant_is_no_identity(self) -> None:
        # the parent read's own row for pid 7001 is read after the enumeration: a PresentMonService created at another instant (the service restarted under the same pid, or another
        # process under the name) is not the enumerated one, so it earns no Intel identity and stays a blocker
        code, sweep, d, out = self.run_start("r5-b1-intel-rebound", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, start_times={7001: 30})
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive", sweep)
        self.assertEqual({r["pid"]: r["identityError"] for r in sweep["livePresentMonProcesses"]}[7001], "process_creation_instant_unbound")
        self.assert_nothing_destructive(d)

    def test_r5_control_a_same_name_process_with_the_same_creation_instant_keeps_its_command_line(self) -> None:
        # the healthy control: the same capture.exe read twice (one creation instant) -- its command line names no session, so it is no candidate and the sweep runs
        code, sweep, d, out = self.run_start("r5-c-same-instant", others=(self.SERVICE_UNREADABLE, self.REUSED), processes=self.INTEL_TREE,
                                             command_lines=((6200, self.REUSED_CMD),), job_session=1, session_ids={6200: 1})
        self.assertEqual(code, 0, out)
        self.assertTrue(sweep["ran"], sweep)
        self.assertEqual(sweep["unidentifiedCaptureOwners"], [])
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-old-killed-job"])

    def test_mutation_a_command_line_bound_by_name_alone_terminates_the_reused_pid_again(self) -> None:
        mutated = mutate(TEMPLATE, " -and $null -ne $started -and $null -ne $commandLines[$candidateId].created -and $commandLines[$candidateId].created -eq $started -and $started -eq $startedAfterPath) {",
                         ") {")
        _code, sweep, d, _out = self.run_start("mut-r5-b1", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), live_after_terminate_of="MLVAttr3-killed-a",
                                               go_live_as=self.REUSED, go_live_command_line=self.REUSED_CMD, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE,
                                               job_session=1, session_ids={6200: 1}, text=mutated, **self.REUSED_STAMPS)
        self.assertIn("MLVAttr3-other-harness-live", self.terminated_names(self.calls(d)), "sol B1 on 2c226cd8")

    def test_r5_candidate_hash_trace_the_pinned_image_hash_is_traced(self) -> None:
        # BACHELOR-CUDA-CANDIDATE-HASH-TRACE-1 (ledger 15:50:50Z, CoS ACK 6473698354): the candidate-image hash passes -TracePath $Trace like every other hash in the job
        image = self.stmp / "r5-hash-trace-other-harness" / "capture.exe"
        code, sweep, d, out = self.run_start("r5-hash-trace", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, (6100, "capture", str(image))), processes=self.INTEL_TREE,
                                             presentmon_sha="PINNED", pinned_copies=(image,))
        self.assertEqual(code, 0, out)
        self.assertEqual({r["pid"]: r["reason"] for r in sweep["livePresentMonProcesses"]}[6100], "pinned_image_sha256")
        trace = (d / "job-trace.txt").read_text(encoding="utf-8") if (d / "job-trace.txt").exists() else ""
        self.assertIn("presentmon-candidate-image-hash start bytes=", trace)

    # controls: GREEN on a79a5a89 and after (they read only fields both heads record)
    def test_r4_control_an_unreadable_registered_service_beside_the_intel_service_does_not_block(self) -> None:
        # the job's session unknown, so only the registration covers it
        code, sweep, d, out = self.run_start("r4-c-service", others=(self.SERVICE_UNREADABLE, (6202, "SomeVendorService", UNREADABLE)), processes=self.INTEL_TREE,
                                             services=((6202, "SomeVendorSvc"),))
        self.assertEqual(code, 0, out)
        self.assertTrue(sweep["ran"], sweep)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-old-killed-job"])

    def test_r4_control_scope_all_is_unchanged_by_an_unidentified_process(self) -> None:
        # no live candidate at all: scope 'all' keeps its behaviour (card r4 item 1)
        code, sweep, d, out = self.run_start("r4-c-scope-all", others=(self.UNIDENTIFIED,), job_session=1, session_ids={6200: 1})
        self.assertEqual(code, 0, out)
        self.assertTrue(sweep["ran"], sweep)
        self.assertEqual(sweep["scope"], "all")
        self.assertEqual(self.terminated_names(self.calls(d)), ["PresentMon", "MLVAttr3-old-killed-job"])

    def test_r4_the_evidence_is_recorded(self) -> None:
        code, sweep, d, out = self.run_start("r4-evidence", others=(self.SERVICE_UNREADABLE, (6202, "SomeVendorService", UNREADABLE)),
                                             processes=self.INTEL_TREE, services=((6202, "SomeVendorSvc"),), job_session=1, session_ids={6202: 0})
        self.assertEqual(code, 0, out)
        self.assertTrue(sweep["ran"], sweep)
        self.assertEqual(sweep["unidentifiedCaptureOwners"], [])
        self.assertEqual(sweep["unidentifiedNonOwnership"], {"jobSessionId": 1, "jobSessionError": None, "heldCount": 1, "registeredServiceCount": 1})

    def test_mutation_the_unreadable_path_condition_back_on_the_hold_sweeps_the_readable_copy_again(self) -> None:
        mutated = mutate(TEMPLATE, "if ($null -eq $commandLineError -and $commandLine.Trim() -eq '') { $unreadableIdentity +=",
                         "if (-not $pathReadable -and $null -eq $commandLineError -and $commandLine.Trim() -eq '') { $unreadableIdentity +=")
        _code, sweep, d, _out = self.run_start("mut-r4-a1", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, (6200, "capture", "C:\\other-harness\\cache\\capture.exe")),
                                               processes=self.INTEL_TREE, job_session=1, session_ids={6200: 1}, text=mutated)
        self.assertIn("MLVAttr3-other-harness-live", self.terminated_names(self.calls(d)), "adversary A1 on 87f6b16c")

    def test_mutation_without_the_unreadable_identity_hold_the_unidentified_capture_is_swept_again(self) -> None:
        mutated = mutate(TEMPLATE, "{ $unreadableIdentity += [pscustomobject]@{", "{ $null = [pscustomobject]@{")
        _code, sweep, d, _out = self.run_start("mut-r4-no-hold", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, self.UNIDENTIFIED), processes=self.INTEL_TREE,
                                               job_session=1, session_ids={6200: 1}, text=mutated)
        self.assertIn("MLVAttr3-other-harness-live", self.terminated_names(self.calls(d)), "Dot's residual: the live session is terminated")

    def test_mutation_without_the_held_service_lookup_a_registered_service_blocks_the_harness_scope(self) -> None:
        mutated = mutate(TEMPLATE, "if ($servicePids.ContainsKey([int]$held.pid)) {", "if ($false) {")
        _code, sweep, d, _out = self.run_start("mut-r4-held-service", others=(self.SERVICE_UNREADABLE, (6202, "SomeVendorService", UNREADABLE)), processes=self.INTEL_TREE,
                                               services=((6202, "SomeVendorSvc"),), text=mutated)
        self.assertEqual(sweep["skippedReason"], "capture_owner_unidentified", "the registration is what cleared it")

    def test_mutation_rechecks_that_ignore_the_unidentified_terminate_under_it(self) -> None:
        mutated = TEMPLATE
        for old in ("            if (@($recheck.unidentified).Count -gt 0) {\n                $record['unidentifiedCaptureOwnerIds'] = @($recheck.unidentified)\n                $record['abortedReason']",
                    "                if (@($recheck.unidentified).Count -gt 0) {\n                    $record['unidentifiedCaptureOwnerIds'] = @($recheck.unidentified)\n                    $record['abortedReason']"):
            mutated = mutate(mutated, old, old.replace("if (@($recheck.unidentified).Count -gt 0) {", "if ($false) {"))
        _code, sweep, d, _out = self.run_start("mut-r4-recheck", sessions=("MLVAttr3-killed-a", "MLVAttr3-other-harness-live"), live_after_terminate_of="MLVAttr3-killed-a",
                                               go_live_as=self.UNIDENTIFIED, others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, job_session=1, session_ids={6200: 1}, text=mutated)
        self.assertIn("MLVAttr3-other-harness-live", self.terminated_names(self.calls(d)))

    def test_mutation_the_presentmon_star_enumeration_terminates_a_renamed_live_capture_again(self) -> None:
        mutated = mutate(TEMPLATE, "foreach ($candidate in @(Get-Process -ErrorAction Stop)) {", "foreach ($candidate in @(Get-Process -Name 'PresentMon*' -ErrorAction Stop)) {")
        _code, sweep, d, _out = self.run_start("mut-r3-name-only", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, self.CAPTURE), processes=self.INTEL_TREE,
                                               command_lines=((6100, self.CAPTURE_CMD),), text=mutated)
        self.assertIn("MLVAttr3-other-harness-live", self.terminated_names(self.calls(d)), "sol B2: the live session is terminated")

    def test_mutation_without_the_command_line_route_a_renamed_capture_is_invisible_again(self) -> None:
        mutated = mutate(TEMPLATE, "$namesSession = ($commandLine -match $sessionCommandLinePattern)", "$namesSession = $false")
        _code, sweep, d, _out = self.run_start("mut-r3-no-cmdline", sessions=self.OTHER_SESSIONS, others=(self.SERVICE_UNREADABLE, self.CAPTURE), processes=self.INTEL_TREE,
                                               command_lines=((6100, self.CAPTURE_CMD),), text=mutated)
        self.assertIn("MLVAttr3-other-harness-live", self.terminated_names(self.calls(d)))

    def test_mutation_a_failed_command_line_query_read_as_none_is_not_fail_closed(self) -> None:
        mutated = mutate(TEMPLATE, "        if ($null -ne $snapshot.commandLineError) {\n            $record['skippedReason'] = 'capture_owner_command_lines_unreadable'",
                         "        if ($false) {\n            $record['skippedReason'] = 'capture_owner_command_lines_unreadable'")
        _code, sweep, d, _out = self.run_start("mut-r3-cim-open", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, command_line_query_fails_from=1, text=mutated)
        # r4: the scope choice now asks the shared helper, which throws on the same error, so the mutation loses the TYPED skip (an untyped error is left) but still touches nothing
        self.assertIsNone(sweep["skippedReason"], "the mutation drops the typed fail-closed skip")
        self.assertIn("capture_owner_command_lines_unreadable", str(sweep["error"]))
        self.assert_nothing_destructive(d)

    def test_mutation_a_recheck_that_ignores_the_failed_query_terminates_on_it(self) -> None:
        mutated = mutate(TEMPLATE, "if ($null -ne $snapshot.commandLineError) { throw ('capture_owner_command_lines_unreadable: ' + $snapshot.commandLineError) }", "")
        _code, sweep, d, _out = self.run_start("mut-r3-recheck-open", sessions=("MLVAttr3-killed-a", "MLVAttr3-killed-b"), others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE,
                                               command_line_query_fails_from=3, text=mutated)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-killed-a", "MLVAttr3-killed-b"], "the mutation terminates under a blind recheck")

    def test_the_bachelor_service_child_never_aborts_the_harness_sweep_on_its_rechecks(self) -> None:
        # the service is alive through EVERY liveness re-check; in harness scope it is positively identified, so both leftover job sessions go
        code, sweep, d, out = self.run_start("service-child-rechecks", sessions=("MLVAttr3-killed-a", "MLVAttr3-killed-b"), others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-killed-a", "MLVAttr3-killed-b"])
        self.assertIsNone(sweep["abortedReason"], sweep)
        self.assertEqual((sweep["deferred"], sweep["remaining"]), ([], []))

    def test_in_harness_scope_a_capture_image_that_appears_mid_sweep_still_stops_it(self) -> None:
        code, sweep, d, out = self.run_start("service-child-mid-sweep", sessions=("MLVAttr3-killed-a", "MLVAttr3-killed-b"), live_after_terminate_of="MLVAttr3-killed-a",
                                             others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["MLVAttr3-killed-a"])
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-killed-b:presentmon_terminate")
        self.assertEqual(sweep["remaining"], ["MLVAttr3-killed-b"])

    def test_a_capture_image_beside_the_service_child_still_skips_the_whole_sweep(self) -> None:
        code, sweep, d, out = self.run_start("service-child-and-capture", others=(self.SERVICE_UNREADABLE, (4900, "PresentMon-2.4.1-x64", UNREADABLE)), processes=self.INTEL_TREE)
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"], sweep)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_mutation_the_service_child_skips_the_whole_sweep_again(self) -> None:
        mutated = mutate(TEMPLATE, "if (@($initial.live).Count -gt 0) {", "if ($true) {")
        _code, sweep, d, _out = self.run_start("mut-service-child", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, text=mutated)
        self.assertFalse(sweep["ran"], "the 2026-10-27 Bachelor state: the orphan of a killed leg is never swept")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_mutation_rechecks_that_count_every_live_process_abort_the_harness_sweep(self) -> None:
        mutated = mutate(TEMPLATE, "if (Test-PresentMonIdentityText $Scope 'harness_sessions') { return [pscustomobject]@{ live = @(Get-PresentMonCaptureBlockerId $snapshot);", "if ($false) { return [pscustomobject]@{ live = @(Get-PresentMonCaptureBlockerId $snapshot);")
        _code, sweep, d, _out = self.run_start("mut-recheck-scope", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, text=mutated)
        # r4: the scope choice asks the same helper now, so the mutation refuses there already (was: at the first re-check)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_mutation_without_the_scope_filter_the_default_session_is_swept_under_an_unidentified_process(self) -> None:
        mutated = mutate(TEMPLATE, "$listed = @($listed | Where-Object { ([string]$_).StartsWith('MLVAttr3-', 'OrdinalIgnoreCase') })", "")
        _code, sweep, d, _out = self.run_start("mut-scope-filter", others=(self.SERVICE_UNREADABLE,), processes=self.INTEL_TREE, text=mutated)
        self.assertIn("PresentMon", self.terminated_names(self.calls(d)))

    def test_an_unreadable_foreign_capture_of_another_version_is_live(self) -> None:
        code, sweep, d, out = self.run_start("foreign-unreadable", others=((4900, "PresentMon-2.4.1-x64", UNREADABLE),))
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"], sweep)
        self.assertEqual(sweep["livePresentMonProcessIds"], [4900])
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_a_readable_foreign_capture_image_that_is_no_service_is_live(self) -> None:
        # another PresentMon version, or a plain PresentMon.exe, in a console capture: its path is readable but its image is a capture image
        code, sweep, d, out = self.run_start("foreign-readable-capture", others=((4901, "PresentMon-2.4.1-x64", "C:\\tools\\PresentMon-2.4.1-x64.exe"), (4902, "PresentMon", "C:\\tools\\PresentMon.exe")))
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"], sweep)
        self.assertEqual(sweep["livePresentMonProcessIds"], [4901, 4902])
        self.assertEqual([r["reason"] for r in sweep["livePresentMonProcesses"]], ["capture_image_name", "capture_image_name"])
        self.assertTrue(all(r["pathReadable"] for r in sweep["livePresentMonProcesses"]))
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_a_readable_path_that_is_neither_a_service_nor_a_capture_image_is_live(self) -> None:
        # r2: a readable path is no identity (a second harness under the same account has one), so this is live and, with no positive identity, a blocker for every scope
        code, sweep, d, out = self.run_start("readable-helper", others=((4950, "PresentMonOverlayHelper", "C:\\Program Files\\Vendor\\overlay.exe"),))
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"], sweep)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive")
        self.assertEqual(sweep["excludedPresentMonProcesses"], [])
        self.assertEqual(sweep["livePresentMonProcesses"][0]["reason"], "readable_path_not_a_registered_service")

    def test_a_service_lookup_that_fails_touches_nothing(self) -> None:
        code, sweep, d, out = self.run_start("lookup-fails", others=(self.SERVICE,), services=self.SERVICE_ROW, service_lookup_fails=True)
        self.assertEqual(code, 0, out)
        self.assertIn("stub Get-CimInstance failure", sweep["error"])
        self.assertFalse(sweep["ran"])
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1, "the capture itself still starts")

    def test_the_service_lookup_is_never_asked_when_no_process_needs_identifying(self) -> None:
        code, sweep, d, out = self.run_start("no-lookup", service_lookup_fails=True)
        self.assertEqual(code, 0, out)
        self.assertTrue(sweep["ran"], sweep)
        self.assertIsNone(sweep["error"])

    def test_the_pinned_executable_is_matched_by_path_as_well_as_by_name(self) -> None:
        # a copy of the pinned binary that carries another PresentMon* name is still a live capture: its image path is the pinned cache path (the enumeration only returns PresentMon* names, so the
        # name must start with PresentMon -- a name that does not is never returned by Get-Process -Name 'PresentMon*')
        code, sweep, d, out = self.run_start("by-path", others=((4343, "PresentMon-renamed", str(self.stmp / "by-path" / "cache" / STUB_EXE)),))
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"])
        self.assertEqual(sweep["livePresentMonProcessIds"], [4343])
        self.assertEqual(sweep["livePresentMonProcesses"][0]["reason"], "pinned_image_path")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_a_renamed_copy_at_the_pinned_path_is_live_whatever_its_name(self) -> None:
        # r3 (sol B2): the enumeration used to be Get-Process -Name 'PresentMon*' (the stub honours -Name like the real cmdlet), so this process was never examined and the sweep ran
        code, sweep, d, out = self.run_start("renamed-at-pinned-path", others=((4344, "renamed-capture", str(self.stmp / "renamed-at-pinned-path" / "cache" / STUB_EXE)),))
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"], sweep)
        self.assertEqual(sweep["livePresentMonProcessIds"], [4344])
        self.assertEqual(sweep["livePresentMonProcesses"][0]["reason"], "pinned_image_path")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_a_process_that_is_no_candidate_by_any_route_is_never_a_blocker(self) -> None:
        # the honest scope of the wider enumeration: another name, another path, another hash, and a command line naming no session -- not examined, the sweep runs
        code, sweep, d, out = self.run_start("not-a-candidate", others=((4345, "explorer", "C:\\Windows\\explorer.exe"),), command_lines=((4345, "C:\\Windows\\explorer.exe /factory"),))
        self.assertEqual(code, 0, out)
        self.assertTrue(sweep["ran"], sweep)
        self.assertEqual((sweep["livePresentMonProcessIds"], sweep["excludedPresentMonProcesses"], sweep["scope"]), ([], [], "all"))

    def test_the_pinned_name_is_live_whatever_its_path_looks_like(self) -> None:
        # the path may read as a long name while $Cache is spelled short (8.3: RUNNER~1), or not read at all: the image name decides and the capture is live either way
        stub = Path(STUB_EXE).stem
        for label, path in (("long", "C:\\Users\\runneradmin\\AppData\\Local\\Temp\\cache\\" + STUB_EXE), ("unreadable", UNREADABLE), ("null", None)):
            code, sweep, d, out = self.run_start(f"pinned-{label}", others=((4360, stub, path),))
            self.assertEqual(code, 0, out)
            self.assertFalse(sweep["ran"], (label, sweep))
            self.assertEqual(sweep["livePresentMonProcessIds"], [4360], label)
            self.assertEqual(sweep["livePresentMonProcesses"][0]["reason"], "pinned_image_name", label)
            self.assertEqual(self.terminated_names(self.calls(d)), [], label)

    def test_the_image_name_is_matched_exactly_not_by_prefix_and_without_regard_to_case(self) -> None:
        stub = Path(STUB_EXE).stem
        code, sweep, d, out = self.run_start("exact-name", others=((4401, f"{stub}-helper", "C:\\Vendor\\helper.exe"), (4402, stub.upper(), "C:\\Vendor\\copy.exe")))
        self.assertEqual(code, 0, out)
        # r2: both are live now (a readable path is no identity); the exact name decides only WHICH reason
        self.assertEqual({r["pid"]: r["reason"] for r in sweep["livePresentMonProcesses"]}, {4401: "readable_path_not_a_registered_service", 4402: "pinned_image_name"},
                         "an upper-case image name of the pinned executable is the pinned image; a longer name that merely starts with it is not")

    def test_an_unreadable_process_list_still_touches_nothing(self) -> None:
        code, sweep, d, out = self.run_start("service-list-throws", get_process_throws=True, others=(self.SERVICE,), services=self.SERVICE_ROW)
        self.assertEqual(code, 0, out)
        self.assertIn("stub Get-Process failure", sweep["error"])
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertFalse(sweep["ran"])

    def test_the_process_list_is_read_with_an_error_action_that_throws(self) -> None:
        snapshot = _slice(TEMPLATE, "function Get-PresentMonProcessSnapshot(", "\nfunction Get-PresentMonLiveProcessId(")
        # r3: every process is enumerated (no -Name filter), and the command lines are read with -ErrorAction Stop too
        self.assertIn("foreach ($candidate in @(Get-Process -ErrorAction Stop)) {", snapshot)
        # r4: the row's image name is read too (a command line counts only for the process it was read from), and the service list is one throwing query
        # r5: and its CreationDate (a command line counts only for the process with that creation instant)
        self.assertIn("Get-CimInstance -ClassName Win32_Process -Property ProcessId, CommandLine, Name, CreationDate -ErrorAction Stop", snapshot)
        self.assertIn("Get-CimInstance -ClassName Win32_Service -Property ProcessId, Name -ErrorAction Stop", snapshot)
        self.assertNotIn("SilentlyContinue", snapshot, "an unreadable list must never read as 'no capture alive'")

    def test_the_pinned_image_name_drops_only_the_exe_extension_of_the_real_pinned_name(self) -> None:
        # the job derives the image name by regex (the publish-write scan allowlists no static member): run the job's own pattern on the real pinned name and on an extension-less one
        pattern = re.search(r"\$pinnedName = \(\[string\]\$PresentMonName\) -replace '([^']+)', ''", TEMPLATE)
        self.assertIsNotNone(pattern, "the pinned image name is derived by a -replace in the snapshot function")
        proc = run_pwsh(["-Command", f"('PresentMon-2.5.1-x64.exe' -replace '{pattern.group(1)}', '') + '|' + ('PresentMon-2.5.1-x64' -replace '{pattern.group(1)}', '')"])
        self.assertEqual(proc.stdout.strip(), "PresentMon-2.5.1-x64|PresentMon-2.5.1-x64", proc.stdout + proc.stderr)

    def test_the_snapshot_uses_no_static_member_the_publish_write_scan_would_reject(self) -> None:
        snapshot = _slice(TEMPLATE, "function Get-PresentMonProcessSnapshot(", "\nfunction Get-PresentMonLiveProcessId(")
        self.assertIsNone(re.search(r"\[[A-Za-z.]+\]::", snapshot), "R4 allowlists static members; the snapshot must use operators only")

    def test_mutation_without_the_service_lookup_the_service_blocks_the_sweep_again(self) -> None:
        mutated = mutate(TEMPLATE, "if ($registered.Count -gt 0) {", "if ($false) {")
        _code, sweep, d, _out = self.run_start("mut-no-service", others=(self.SERVICE_UNREADABLE,), services=self.SERVICE_ROW, text=mutated)
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive", "the registered service reads as unidentified: nothing is swept")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_mutation_an_unreadable_path_read_as_not_live_sweeps_under_an_unidentified_process(self) -> None:
        mutated = mutate(TEMPLATE, "if (-not $pathReadable) { $reason = 'unreadable_path_not_a_registered_service' }", "if (-not $pathReadable) { $serviceName = $null }")
        _code, sweep, d, _out = self.run_start("mut-unreadable", others=(self.SERVICE_UNREADABLE,), text=mutated)
        self.assertTrue(sweep["ran"], "sol's repro: ran=true, error=null, the sweep terminates under an unidentified PresentMon")
        self.assertIn("PresentMon", self.terminated_names(self.calls(d)), "the default session is terminated under an unidentified PresentMon")

    def test_mutation_a_failing_service_lookup_read_as_no_service_is_not_fail_closed(self) -> None:
        mutated = mutate(TEMPLATE, "Get-CimInstance -ClassName Win32_Service -Filter \"ProcessId = $candidateId\" -ErrorAction Stop", "Get-CimInstance -ClassName Win32_Service -Filter \"ProcessId = $candidateId\" -ErrorAction SilentlyContinue")
        _code, sweep, d, _out = self.run_start("mut-lookup", others=((4950, "PresentMonOverlayHelper", "C:\\Program Files\\Vendor\\overlay.exe"),), service_lookup_fails=True, text=mutated)
        # r2: the readable-path process is live either way, so the mutation no longer sweeps; what it loses is the evidence -- the failed lookup no longer reaches `error`
        self.assertIsNone(sweep["error"], "the mutation reads a failed lookup as 'not a service' silently")
        _code, sweep, _d, _out = self.run_start("unmut-lookup", others=((4950, "PresentMonOverlayHelper", "C:\\Program Files\\Vendor\\overlay.exe"),), service_lookup_fails=True)
        self.assertIn("stub Get-CimInstance failure", sweep["error"])

    def test_a_path_getter_that_throws_reads_as_unreadable_not_as_an_error(self) -> None:
        # measured on pwsh 7.6: PowerShell turns a throwing .NET property getter into $null (so the job's try/catch around .Path is defence in depth and removing it changes nothing a test can see);
        # what matters, and is pinned here, is that the unreadable path is recorded as pathReadable=false and the process stays live unless it is a registered service
        code, sweep, d, out = self.run_start("getter-throws", others=((4361, "PresentMon-2.4.1-x64", UNREADABLE),))
        self.assertEqual(code, 0, out)
        self.assertIsNone(sweep["error"])
        self.assertEqual(sweep["livePresentMonProcesses"], [{"name": "PresentMon-2.4.1-x64", "pid": 4361, "pathReadable": False, "reason": "unreadable_path_not_a_registered_service",
                                                             "nonCaptureIdentity": None, "parentName": None, "parentPid": None, "identityError": None}])

    def test_mutation_a_readable_foreign_capture_image_loses_only_its_reason_label(self) -> None:
        # r2: a readable path is no identity, so the capture-image arm decides the recorded reason only; the foreign capture stays live and the sweep stays off it
        mutated = mutate(TEMPLATE, "elseif ($candidateName -imatch $captureImagePattern) { $reason = 'capture_image_name' }", "elseif ($false) { $reason = 'capture_image_name' }")
        _code, sweep, d, _out = self.run_start("mut-capture-image", others=((4901, "PresentMon-2.4.1-x64", "C:\\tools\\PresentMon-2.4.1-x64.exe"),), text=mutated)
        self.assertFalse(sweep["ran"])
        self.assertEqual(sweep["livePresentMonProcesses"][0]["reason"], "readable_path_not_a_registered_service")
        self.assertEqual(self.terminated_names(self.calls(d)), [])

    def test_mutation_a_readable_unidentified_process_read_as_excluded_sweeps_under_a_second_harness(self) -> None:
        # the base rule, restored: a readable path that is no capture image was excluded, so scope all stopped the other harness's live session
        mutated = mutate(TEMPLATE, "else { $reason = 'readable_path_not_a_registered_service' }", "else { $reason = $null }")
        _code, sweep, d, _out = self.run_start("mut-readable-excluded", others=(self.CUSTOM_READABLE,), text=mutated)
        self.assertTrue(sweep["ran"])
        self.assertIn("MLVAttr3-old-killed-job", self.terminated_names(self.calls(d)))

    def test_mutation_a_name_prefix_match_lets_every_presentmon_star_process_be_live(self) -> None:
        # the converse of the Bachelor bug: a registered service must not be recognised by name alone, so the name arm is the pinned name only
        mutated = mutate(TEMPLATE, "if (Test-PresentMonIdentityText $candidateName $pinnedName) {", "if ($candidateName -like 'PresentMon*') {")
        _code, sweep, d, _out = self.run_start("mut-prefix", others=(self.SERVICE,), services=self.SERVICE_ROW, text=mutated)
        self.assertFalse(sweep["ran"])
        self.assertEqual(sweep["livePresentMonProcessIds"], [7001])

    def test_mutation_without_the_path_match_a_pinned_path_copy_reads_as_no_capture(self) -> None:
        mutated = mutate(TEMPLATE, "elseif ($pathReadable -and (Test-PresentMonIdentityText $candidatePath $pinnedPath)) { $reason = 'pinned_image_path' }", "elseif ($false) { $reason = 'pinned_image_path' }")
        _code, sweep, d, _out = self.run_start("mut-path", others=((4343, "PresentMon-renamed", str(self.stmp / "mut-path" / "cache" / STUB_EXE)),), text=mutated)
        # r2: the copy stays live through the fail-closed readable-path arm; without the path arm the record loses the evidence that it IS the pinned binary
        self.assertFalse(sweep["ran"])
        self.assertEqual(sweep["livePresentMonProcesses"][0]["reason"], "readable_path_not_a_registered_service")

    def test_mutation_a_case_sensitive_name_match_misses_the_pinned_image(self) -> None:
        stub = Path(STUB_EXE).stem
        mutated = mutate(TEMPLATE, "if (Test-PresentMonIdentityText $candidateName $pinnedName) {", "if ($candidateName -ceq $pinnedName) {")
        _code, sweep, d, _out = self.run_start("mut-case", others=((4402, stub.upper(), "C:\\Vendor\\copy.exe"),), text=mutated)
        self.assertFalse(sweep["ran"], "r2: still live (no identity), so still never swept under")
        self.assertEqual(sweep["livePresentMonProcesses"][0]["reason"], "readable_path_not_a_registered_service", "the mutation no longer recognises the pinned image")

    def test_mutation_without_the_name_match_a_pinned_capture_with_an_aliased_path_is_not_recognised(self) -> None:
        stub = Path(STUB_EXE).stem
        mutated = mutate(TEMPLATE, "if (Test-PresentMonIdentityText $candidateName $pinnedName) { $reason = 'pinned_image_name' }", "if ($false) { $reason = 'pinned_image_name' }")
        _code, sweep, d, _out = self.run_start("mut-alias", others=((4360, stub, "C:\\Users\\runneradmin\\AppData\\Local\\Temp\\cache\\" + STUB_EXE),), text=mutated)
        self.assertFalse(sweep["ran"])
        self.assertEqual(sweep["livePresentMonProcesses"][0]["reason"], "readable_path_not_a_registered_service",
                         "the path arm alone cannot match a path spelled another way (8.3 versus long); only the name arm records it as the pinned image")

    def test_mutation_without_the_excluded_record_the_service_leaves_no_evidence(self) -> None:
        mutated = mutate(TEMPLATE, "$record['excludedPresentMonProcesses'] = @($snapshot.excluded)", "$null = $snapshot")
        _code, sweep, _d, _out = self.run_start("mut-excluded", others=(self.SERVICE,), services=self.SERVICE_ROW, text=mutated)
        self.assertEqual(sweep["excludedPresentMonProcesses"], [])

    def test_mutation_without_the_path_readable_flag_the_record_cannot_tell_an_unreadable_path(self) -> None:
        mutated = mutate(TEMPLATE, "service = $serviceName; pathReadable = $pathReadable;", "service = $serviceName; pathReadable = $true;")
        _code, sweep, _d, _out = self.run_start("mut-readable", others=(self.SERVICE_UNREADABLE,), services=self.SERVICE_ROW, text=mutated)
        self.assertTrue(sweep["excludedPresentMonProcesses"][0]["pathReadable"], "the mutation reports an unreadable path as readable")
        _code, sweep, _d, _out = self.run_start("unmut-readable", others=(self.SERVICE_UNREADABLE,), services=self.SERVICE_ROW)
        self.assertFalse(sweep["excludedPresentMonProcesses"][0]["pathReadable"])

    def test_the_candidate_record_never_carries_a_path(self) -> None:
        _code, sweep, d, _out = self.run_start("no-path-text", others=(self.SERVICE, (4901, "PresentMon-2.4.1-x64", "C:\\tools\\PresentMon-2.4.1-x64.exe")), services=self.SERVICE_ROW)
        text = json.dumps(sweep) + (d / "trace.log").read_text(encoding="utf-8")
        self.assertNotIn("Program Files", text)
        self.assertNotIn("C:\\\\tools", text)
        self.assertNotIn("C:\\tools", text)

    def test_a_presentmon_that_appears_while_the_listing_runs_is_never_swept(self) -> None:
        code, sweep, d, out = self.run_start("late-live", live_pids=(4242,), live_from_second_check=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertFalse(sweep["ran"])
        self.assertEqual(sweep["skippedReason"], "presentmon_process_started_during_sweep")
        self.assertEqual(sweep["livePresentMonProcessIds"], [4242])

    def test_a_host_with_no_orphan_runs_the_sweep_and_touches_nothing(self) -> None:
        code, sweep, d, out = self.run_start("clean", sessions=("Circular Kernel Context Logger",))
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertTrue(sweep["ran"])
        self.assertEqual((sweep["listed"], sweep["actions"], sweep["remaining"]), ([], [], []))

    def test_logman_stop_runs_only_for_a_session_still_listed_after_the_presentmon_terminate(self) -> None:
        code, sweep, d, out = self.run_start("fallback", helper_works=False, logman_stop_works=True)
        self.assertEqual(code, 0, out)
        stopped = [l.strip() for l in (d / "stopped.txt").read_text(encoding="utf-8").splitlines() if l.strip()]
        self.assertEqual(stopped, ["PresentMon", "MLVAttr3-old-killed-job"])
        methods = [(a["session"], a["method"], a["exitCode"]) for a in sweep["actions"]]
        self.assertEqual(methods, [("PresentMon", "presentmon_terminate", 1), ("MLVAttr3-old-killed-job", "presentmon_terminate", 1),
                                   ("PresentMon", "logman_stop", 0), ("MLVAttr3-old-killed-job", "logman_stop", 0)])
        self.assertEqual(sweep["remaining"], [])

    def test_a_successful_terminate_never_needs_logman_stop(self) -> None:
        _code, sweep, d, _out = self.run_start("no-fallback")
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")
        self.assertNotIn("logman_stop", [a["method"] for a in sweep["actions"]])

    def test_a_session_that_survives_both_is_recorded_as_remaining_and_the_capture_still_starts(self) -> None:
        code, sweep, d, out = self.run_start("stubborn", helper_works=False, logman_stop_works=False)
        self.assertEqual(code, 0, out)
        self.assertEqual(sweep["remaining"], ["PresentMon", "MLVAttr3-old-killed-job"], "an orphan that could not be removed is evidence, not silence")
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1)
        self.assertIn("remaining", (d / "trace.log").read_text(encoding="utf-8"))

    def test_a_sweep_that_fails_is_recorded_and_never_blocks_the_capture(self) -> None:
        code, sweep, d, out = self.run_start("sweep-throws", get_process_throws=True)
        self.assertEqual(code, 0, out)
        self.assertIn("stub Get-Process failure", sweep["error"])
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1)

    def test_a_logman_listing_that_fails_is_recorded_and_terminates_nothing(self) -> None:
        code, sweep, d, out = self.run_start("query-fails", logman_query_fails=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertTrue(sweep["error"] or sweep["listError"], sweep)
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1)

    # --- r2 (sol blocker 1, fable UM-SWEEP-FALLBACK-SCOPE-1): the sweep acts only on names it listed before its second liveness check, and re-checks liveness before every action
    def test_the_fallback_never_stops_a_session_that_was_not_in_the_orphan_list(self) -> None:
        # sol's repro: no candidate at the scan; another capture starts and its MLVAttr3-* session is in the NEXT listing (the one the fallback reads)
        code, sweep, d, out = self.run_start("late-session", sessions=("Circular Kernel Context Logger",), extra_from_query=2)
        self.assertEqual(code, 0, out)
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "a session the scan did not list is never stopped")
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertEqual(sweep["actions"], [])
        self.assertEqual(sweep["remaining"], [], "nothing the scan listed is left")
        self.assertEqual(sweep["newlyListed"], ["MLVAttr3-another-live-job"], "what appeared after the scan is evidence, never a target")

    def test_the_fallback_leaves_a_session_that_appeared_after_the_scan_even_beside_a_real_orphan(self) -> None:
        code, sweep, d, out = self.run_start("late-beside-orphan", sessions=("PresentMon",), helper_works=False, extra_from_query=2)
        self.assertEqual(code, 0, out)
        self.assertEqual([l.strip() for l in (d / "stopped.txt").read_text(encoding="utf-8").splitlines() if l.strip()], ["PresentMon"])
        self.assertEqual(sweep["newlyListed"], ["MLVAttr3-another-live-job"])

    def test_a_presentmon_that_appears_after_one_terminate_stops_the_sweep_before_the_next_one(self) -> None:
        code, sweep, d, out = self.run_start("live-mid-terminate", live_after_terminate_of="PresentMon")
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["PresentMon"], "the second orphan is not touched once a PresentMon process is alive")
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")
        self.assertEqual(sweep["abortedReason"], "presentmon_process_started_during_sweep")
        self.assertEqual(sweep["abortedBefore"], "MLVAttr3-old-killed-job:presentmon_terminate")
        self.assertEqual(sweep["livePresentMonProcessIds"], [5151])
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1, "the capture itself still starts")
        self.assertIn("presentmon_process_started_during_sweep", (d / "trace.log").read_text(encoding="utf-8"))

    def test_a_presentmon_that_appears_after_the_terminates_stops_the_sweep_before_any_logman_stop(self) -> None:
        code, sweep, d, out = self.run_start("live-before-stop", helper_works=False, live_after_terminate_of="MLVAttr3-old-killed-job")
        self.assertEqual(code, 0, out)
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", "logman stop is never issued under a live PresentMon")
        self.assertEqual(sweep["abortedReason"], "presentmon_process_started_during_sweep")
        self.assertEqual(sweep["abortedBefore"], "PresentMon:logman_stop")
        self.assertEqual(sweep["remaining"], ["PresentMon", "MLVAttr3-old-killed-job"], "what was left is recorded")

    def test_mutation_without_the_orphan_list_scope_the_fallback_stops_another_jobs_session(self) -> None:
        mutated = mutate(TEMPLATE, "$stillListed = @($listed | Where-Object { $afterTerminateNames -contains $_ })", "$stillListed = @($afterTerminateNames)")
        _code, _sweep, d, _out = self.run_start("mut-scope", sessions=("Circular Kernel Context Logger",), extra_from_query=2, text=mutated)
        self.assertIn("MLVAttr3-another-live-job", (d / "stopped.txt").read_text(encoding="utf-8"), "sol's repro: the live capture's session is stopped")

    def test_mutation_without_the_per_terminate_liveness_check_the_sweep_goes_on_under_a_live_capture(self) -> None:
        mutated = mutate(TEMPLATE, "if ($liveBeforeTerminate.Count -gt 0) {", "if ($false) {")
        _code, _sweep, d, _out = self.run_start("mut-term-live", live_after_terminate_of="PresentMon", text=mutated)
        self.assertEqual(self.terminated_names(self.calls(d)), ["PresentMon", "MLVAttr3-old-killed-job"])

    def test_mutation_without_the_per_stop_liveness_check_logman_stops_under_a_live_capture(self) -> None:
        mutated = mutate(TEMPLATE, "if ($liveBeforeStop.Count -gt 0) {", "if ($false) {")
        _code, _sweep, d, _out = self.run_start("mut-stop-live", helper_works=False, live_after_terminate_of="MLVAttr3-old-killed-job", text=mutated)
        self.assertNotEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")

    # --- r2 hardening: a wide name, a transient listing failure, a middle listing that fails, a logman that stalls
    def test_a_wide_session_name_in_the_real_layout_is_terminated_by_the_executed_sweep(self) -> None:
        wide = ModuleFunctionTests.WIDE_JOB_SESSION
        code, sweep, d, out = self.run_start("wide", sessions=("PresentMon", wide))
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), ["PresentMon", wide])
        self.assertEqual((sweep["listed"], sweep["remaining"]), (["PresentMon", wide], []))

    def test_a_transient_listing_failure_is_retried_once(self) -> None:
        code, sweep, d, out = self.run_start("retry", query_exits={1: 1})
        self.assertEqual(code, 0, out)
        self.assertTrue(sweep["ran"], sweep)
        self.assertEqual(sweep["listAttempts"], 2)
        self.assertEqual(self.terminated_names(self.calls(d)), ["PresentMon", "MLVAttr3-old-killed-job"])
        self.assertIsNone(sweep["listError"])

    def test_a_listing_that_fails_twice_is_recorded_after_two_attempts_and_terminates_nothing(self) -> None:
        code, sweep, d, out = self.run_start("retry-twice", query_exits={1: 1, 2: 1})
        self.assertEqual(code, 0, out)
        self.assertFalse(sweep["ran"])
        self.assertEqual(sweep["listAttempts"], 2)
        self.assertIn("attempts=2", sweep["listError"])
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1)

    def test_a_failed_middle_listing_is_a_recorded_verification_failure(self) -> None:
        # sol's repro: the query after the terminates fails with an exit code and no exception text; the survivor must not read as a clean listing
        code, sweep, _d, out = self.run_start("middle-fails", query_exits={2: 5, 3: 5})
        self.assertEqual(code, 0, out)
        self.assertIn("afterTerminate exit=5", sweep["listError"])

    def test_a_logman_that_stalls_is_cut_off_and_recorded_and_the_capture_still_starts(self) -> None:
        code, sweep, d, out = self.run_start("hang-query", logman_hangs=True, logman_timeout_seconds=1)
        self.assertEqual(code, 0, out)
        self.assertIn("did not exit within 1 s", sweep["listError"])
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1)

    def test_a_logman_stop_that_stalls_is_cut_off_and_recorded(self) -> None:
        # the deadline must exceed a pwsh stub's own start-up, which the query before the stop also pays
        code, sweep, d, out = self.run_start("hang-stop", helper_works=False, logman_stop_hangs=True, logman_timeout_seconds=4)
        self.assertEqual(code, 0, out)
        stops = [a for a in sweep["actions"] if a["method"] == "logman_stop"]
        self.assertEqual([(a["session"], a["timedOut"]) for a in stops], [("PresentMon", True), ("MLVAttr3-old-killed-job", True)])
        self.assertEqual(sweep["remaining"], ["PresentMon", "MLVAttr3-old-killed-job"])
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1)

    def test_mutation_without_the_listing_retry_a_transient_failure_skips_the_sweep(self) -> None:
        mutated = mutate(TEMPLATE, "Start-Sleep -Milliseconds 500", "return [pscustomobject]@{ exitCode = $listing.exitCode; text = $listing.text; error = $listing.error; timedOut = $listing.timedOut; attempts = 1 }")
        _code, sweep, d, _out = self.run_start("mut-retry", query_exits={1: 1}, text=mutated)
        self.assertFalse(sweep["ran"])
        self.assertEqual(self.terminated_names(self.calls(d)), [], "the UM state: one transient listing error and the orphan stays")

    def test_mutation_without_the_middle_listing_exit_code_the_failed_query_is_unrecorded(self) -> None:
        mutated = mutate(TEMPLATE, "$null -ne $afterTerminate.error -or $afterTerminate.exitCode -ne 0 -or ", "$null -ne $afterTerminate.error -or ")
        _code, sweep, _d, _out = self.run_start("mut-predicate", query_exits={2: 5, 3: 5}, text=mutated)
        self.assertIsNone(sweep["listError"])

    def test_the_job_hands_every_logman_wrapper_its_deadline(self) -> None:
        sweep = _slice(TEMPLATE, "function Get-PresentMonEtsListing(", "\nfunction Split-PresentMonCsvLine(")
        self.assertEqual(sweep.count("-TimeoutSeconds (Get-PresentMonLogmanTimeoutSecond)"), 3, "two listing attempts and the stop")
        self.assertEqual(sweep.count("Get-AttrCudaEtsSessionListing -LogmanPath"), 2)
        self.assertEqual(sweep.count("Stop-AttrCudaEtsSession -SessionName $name -LogmanPath"), 1)

    def test_without_the_callers_record_table_nothing_is_swept(self) -> None:
        # the table is the opt-in: the other suites that execute Start-PresentMonCapture never reach a real logman or session
        code, _sweep, d, out = self.run_start("not-enabled", enabled=False)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), [])
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")

    def test_the_job_creates_the_record_table_before_it_starts_the_capture(self) -> None:
        init = TEMPLATE.index("$presentMonOrphanSweep = [ordered]@{")
        self.assertLess(init, TEMPLATE.index("$presentMonProc = Start-PresentMonCapture $presentMonPath"))

    def test_mutation_without_the_sweep_the_orphan_survives_again(self) -> None:
        mutated = mutate(TEMPLATE, "$sweepResult = Invoke-PresentMonOrphanSweep", "$sweepResult = [ordered]@{ ran = $false }")
        code, _sweep, d, out = self.run_start("mut-nosweep", text=mutated)
        self.assertEqual(code, 0, out)
        self.assertEqual(self.terminated_names(self.calls(d)), [], "the UM state of 2026-10-03: the orphan stays and starves the next capture")

    def test_mutation_without_the_live_process_guard_a_live_capture_is_swept(self) -> None:
        # three guards (before the listing, again right after it, and before each terminate -- the stop's own is pinned in the r2 tests): each mutation alone leaves the others standing,
        # so all are removed together and then each singly
        both = mutate(mutate(mutate(TEMPLATE, "if ($live.Count -gt 0) {", "if ($false) {"), "if ($liveNow.Count -gt 0) {", "if ($false) {"), "if ($liveBeforeTerminate.Count -gt 0) {", "if ($false) {")
        _code, _sweep, d, _out = self.run_start("mut-guard", live_pids=(4242,), text=both)
        self.assertNotEqual(self.terminated_names(self.calls(d)), [], "the mutation sweeps under a live PresentMon -- the guards are what stop it")
        first_only = mutate(TEMPLATE, "if ($live.Count -gt 0) {", "if ($false) {")
        _code, sweep, d2, _out = self.run_start("mut-guard-first", live_pids=(4242,), live_from_second_check=False, text=first_only)
        self.assertEqual(self.terminated_names(self.calls(d2)), [], "the second guard still holds when the first is gone")
        self.assertEqual(sweep["skippedReason"], "presentmon_process_started_during_sweep")
        second_only = mutate(mutate(TEMPLATE, "if ($liveNow.Count -gt 0) {", "if ($false) {"), "if ($liveBeforeTerminate.Count -gt 0) {", "if ($false) {")
        _code, _sweep, d3, _out = self.run_start("mut-guard-second", live_pids=(4242,), live_from_second_check=True, text=second_only)
        self.assertNotEqual(self.terminated_names(self.calls(d3)), [], "without the second guard a capture that starts during the listing is swept")

    def test_mutation_without_the_record_the_sweep_leaves_no_evidence(self) -> None:
        mutated = mutate(TEMPLATE, "$presentMonOrphanSweep[$key] = $sweepResult[$key]", "$null = $key")
        _code, sweep, _d, _out = self.run_start("mut-record", text=mutated)
        self.assertEqual(sweep, {})

    def test_mutation_without_the_logman_fallback_a_stubborn_session_is_never_stopped(self) -> None:
        mutated = mutate(TEMPLATE, "$stopResult = Stop-AttrCudaEtsSession -SessionName $name -LogmanPath ([string]$presentMonLogmanPath) -TimeoutSeconds (Get-PresentMonLogmanTimeoutSecond)",
                         "$stopResult = [pscustomobject]@{ exitCode = 1; error = $null }")
        _code, sweep, d, _out = self.run_start("mut-fallback", helper_works=False, text=mutated)
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "")
        self.assertEqual(sweep["remaining"], ["PresentMon", "MLVAttr3-old-killed-job"])


# --------------------------------------------------------------------------------------------------------------------- the own-name phase (BACHELOR-PRESENTMON-SWEEP-UNREACHABLE-1)
# The 2026-12-07 Bachelor shape (lane-BACHELOR-PRESENTMON-ORPHAN-1 r1, summary.md): the legacy sweep can never run there -- Intel's SYSTEM PresentMonService (pid 195968) has no readable
# StartTime or path under the Limited agent token, so it is an unbound live PresentMon (skipped=presentmon_process_alive); and Idle, System and ~90 more have no readable command line. The
# orphaned session of the job killed at 2026-12-05T23:42:46Z starved every capture for 35.5 h. The own-name phase sweeps an MLVAttr3-<jobId> session only on the job's OWN record
# (logs\<jobId>.presentmon-owner.json, written by the job that owned the session) whose owner process is provably gone (no Win32_Process row, or one with another creation instant), with
# the agent's running\ markers as an extra veto. Nothing else is ever a candidate.
SEED_SESSION = "MLVAttr3-playback-attr-3-cuda-3695f2615b0b-M16-1243-20261205-173335"
LIVE_SESSION = "MLVAttr3-playback-attr-3-cuda-3695f2615b0b-M16-1243-20261207-120000"
OWNER_SCHEMA = "mlvapp.presentmon-session-owner.v1"
DEAD_PID = 31337
LIVE_PID = 41414
OWNER_CREATED = "2026-12-05T17:33:35.123456Z"
REUSED_CREATED = "2026-12-06T09:00:00.000000Z"
SELF_CREATED = "2026-12-07T10:00:00.654321Z"
FOREIGN_LOST_TOKEN = "PRESENTMON_SWEEP_FOREIGN_SESSION_LOST"
BACHELOR_OTHERS = ((195968, "PresentMonService", UNREADABLE), (0, "Idle", UNREADABLE), (4, "System", UNREADABLE), (812, "fontdrvhost", UNREADABLE))
BACHELOR_PROCESSES = ((195968, "PresentMonService", 190016, "2026-12-05T20:10:58.055+00:00"), (190016, "IntelGraphicsSoftware.Service.exe", 1200, "2026-12-05T20:10:50+00:00"))
BACHELOR_SESSIONS = ("pm2_igs", SEED_SESSION, "Circular Kernel Context Logger")


def own_record_ps(session: str, file_job_id: str | None = None, session_field: str | None = None, job_field: str | None = None, owner_pid: int = DEAD_PID,
                  created: str = OWNER_CREATED, age_seconds: int = 600, schema: str = OWNER_SCHEMA, raw: str | None = None) -> str:
    """PowerShell that writes an owner record under $Root\\logs, at the path the session's name maps to (session_field / job_field: PowerShell expressions for a field that differs)."""
    job_id = session[9:] if file_job_id is None else file_job_id
    path = f"(Join-Path $Root ('logs\\' + {ps_quote(job_id)} + '.presentmon-owner.json'))"
    if raw is not None:
        return f"Set-Content -LiteralPath {path} -Value {ps_quote(raw)} -Encoding utf8\n"
    return (f"Set-Content -LiteralPath {path} -Encoding utf8 -Value (([ordered]@{{ schema = {ps_quote(schema)}; sessionName = {session_field or ps_quote(session)}; "
            f"jobId = {job_field or ps_quote(job_id)}; ownerPid = {owner_pid}; ownerCreatedUtc = {ps_quote(created)}; "
            f"writtenUtc = (Get-Date).ToUniversalTime().AddSeconds(-1 * ({age_seconds})).ToString('o') }}) | ConvertTo-Json -Compress)\n")


def marker_ps(name: str = "job-self", child_pid: str = "$PID", raw: str | None = None, file_name: str | None = None) -> str:
    """PowerShell that writes one agent marker under $Root\\running (the agent's own schema; childPid a PowerShell expression)."""
    path = f"(Join-Path $Root ('running\\' + {ps_quote(file_name or (name + '.started.json'))}))"
    if raw is not None:
        return f"Set-Content -LiteralPath {path} -Value {ps_quote(raw)} -Encoding utf8\n"
    return (f"Set-Content -LiteralPath {path} -Encoding utf8 -Value (([ordered]@{{ schema = 'mlvapp.agent.started.v1'; jobId = {ps_quote(name)}; phase = 'launched'; "
            f"status = 'started'; childPid = {child_pid} }}) | ConvertTo-Json -Compress)\n")


SELF_ROW_HOOK = ("    if ($ClassName -eq 'Win32_Process' -and $want -eq $PID) { [pscustomobject]@{ ProcessId = $PID; Name = 'pwsh.exe'; ParentProcessId = 1; "
                 f"CreationDate = [DateTimeOffset]::Parse('{SELF_CREATED}') }}; return }}\n")


def owner_hook(pid: int = DEAD_PID, kind: str = "absent", alive_from: int = 0, counter: str = "ownerReads") -> str:
    """The stub's answer to Get-CimInstance Win32_Process -Filter "ProcessId = <pid>": absent (no row), alive (the record's own instant), reused (a later instant), throws, null
    (a row with no CreationDate), two (two rows); alive_from=N answers alive from the Nth read of that pid on (the owner process appears between two checks)."""
    rows = {"absent": "",
            "alive": f"[pscustomobject]@{{ ProcessId = {pid}; Name = 'pwsh.exe'; ParentProcessId = 1; CreationDate = [DateTimeOffset]::Parse('{OWNER_CREATED}') }}",
            "reused": f"[pscustomobject]@{{ ProcessId = {pid}; Name = 'notepad.exe'; ParentProcessId = 1; CreationDate = [DateTimeOffset]::Parse('{REUSED_CREATED}') }}",
            "throws": "Write-Error 'stub Win32_Process access denied'",
            "null": f"[pscustomobject]@{{ ProcessId = {pid}; Name = 'pwsh.exe'; ParentProcessId = 1; CreationDate = $null }}",
            "two": (f"[pscustomobject]@{{ ProcessId = {pid}; Name = 'pwsh.exe'; ParentProcessId = 1; CreationDate = [DateTimeOffset]::Parse('{REUSED_CREATED}') }}; "
                    f"[pscustomobject]@{{ ProcessId = {pid}; Name = 'pwsh.exe'; ParentProcessId = 1; CreationDate = [DateTimeOffset]::Parse('{OWNER_CREATED}') }}")}
    alive = rows["alive"]
    body = f"if ({alive_from} -gt 0 -and $global:{counter} -ge {alive_from}) {{ {alive} }} else {{ {rows[kind]} }}" if alive_from else rows[kind]
    return (f"    if ($ClassName -eq 'Win32_Process' -and $want -eq {pid}) {{ $global:{counter} = 1 + [int]$global:{counter}; {body}; return }}\n")


@requires_windows_pwsh
class OwnSessionSweepTests(SliceHarness, unittest.TestCase):
    """The own-name phase at the top of Invoke-PresentMonOrphanSweep and the owner record Start-PresentMonCapture writes before the spawn, executed (the real template text) against
    the same stubs as SweepExecutedTests plus an agent root with owner records and running\\ markers."""

    run_start = SweepExecutedTests.run_start
    calls = staticmethod(SweepExecutedTests.calls)
    terminated_names = staticmethod(SweepExecutedTests.terminated_names)

    def setUp(self) -> None:
        self.make_slice_dir()

    def bachelor(self, name: str, setup: str = "", hooks: str = "", sessions: tuple[str, ...] = BACHELOR_SESSIONS, **kw) -> tuple[int, dict, Path, str]:
        """The 2026-12-07 Bachelor host: the unbound Intel service, three processes with no readable command line, the agent root, this job's own marker."""
        kw.setdefault("others", BACHELOR_OTHERS)
        kw.setdefault("start_times", {195968: None})
        kw.setdefault("processes", BACHELOR_PROCESSES)
        return self.run_start(name, sessions=sessions, root_setup=marker_ps() + setup, cim_hook=SELF_ROW_HOOK + hooks, **kw)

    @staticmethod
    def own(sweep: dict) -> dict:
        return sweep["ownPhase"]

    @staticmethod
    def verdicts(sweep: dict) -> dict:
        return {s["name"]: s["verdict"] for s in sweep["ownPhase"]["sessions"]}

    @staticmethod
    def stopped(d: Path) -> list[str]:
        return [l.strip() for l in (d / "stopped.txt").read_text(encoding="utf-8").splitlines() if l.strip()]

    def assert_untouched(self, sweep: dict, d: Path, out: str) -> None:
        self.assertEqual(self.terminated_names(self.calls(d)), [], out)
        self.assertEqual(self.stopped(d), [], out)

    # --- (a) post-upgrade prevention of the 2026-12-07 Bachelor host shape (Intel PresentMonService + unidentified processes)
    def test_the_20261207_shape_sweeps_the_dead_jobs_session_before_the_spawn(self) -> None:
        # Post-upgrade captures write a bound v1 owner record before spawning; pre-upgrade Dec 5 orphans without one fail closed (see test_k6_5) and required one-time BACHELOR-PRESENTMON-ORPHAN-1 reap.
        code, sweep, d, out = self.bachelor("dec07", own_record_ps(SEED_SESSION))
        self.assertEqual(code, 0, out)
        calls = self.calls(d)
        self.assertEqual(self.terminated_names(calls), [SEED_SESSION], "exactly the dead job's session")
        spawn = [i for i, c in enumerate(calls) if "--process_name" in c]
        self.assertEqual(len(spawn), 1)
        self.assertTrue(all(i < spawn[0] for i, c in enumerate(calls) if "--terminate_existing_session" in c), "the sweep precedes the spawn")
        own = self.own(sweep)
        self.assertTrue(own["ran"], own)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "swept"})
        entry = own["sessions"][0]
        self.assertEqual((entry["ownerPid"], entry["ownerRow"]), (DEAD_PID, "absent"))
        self.assertGreaterEqual(entry["recordAgeSeconds"], 590)
        self.assertEqual([a["method"] for a in entry["actions"]], ["presentmon_terminate"])
        self.assertEqual(sweep["skippedReason"], "presentmon_process_alive", "the legacy part stays honest: it still cannot run here")
        self.assertEqual(self.stopped(d), [], "pm2_igs and the kernel logger are never stopped")
        for foreign in ("pm2_igs", "Circular Kernel Context Logger"):
            self.assertIn(foreign, own["foreignBefore"])
            self.assertIn(foreign, own["foreignAfter"])
        self.assertEqual(own["foreignLost"], [])
        self.assertEqual((own["intelServicePidsBefore"], own["intelServicePidsAfter"]), ([195968], [195968]))
        self.assertNotIn(FOREIGN_LOST_TOKEN, json.dumps(own))
        self.assertGreaterEqual(own["listAttempts"], 1)
        self.assertIsNone(own["listError"])
        trace = (d / "trace.log").read_text(encoding="utf-8")
        self.assertIn("step presentmon-own-session-sweep", trace)
        self.assertIn(SEED_SESSION + ":swept", trace)
        self.assertNotIn(str(d), trace, "the trace line is path-free")

    def test_a_reused_owner_pid_is_swept(self) -> None:
        _code, sweep, d, out = self.bachelor("reused", own_record_ps(SEED_SESSION), hooks=owner_hook(kind="reused"))
        self.assertEqual(self.terminated_names(self.calls(d)), [SEED_SESSION], out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "swept"})
        self.assertEqual(self.own(sweep)["sessions"][0]["ownerRow"], "reused")

    def test_a_failed_terminate_falls_back_to_logman_stop_for_that_one_name(self) -> None:
        _code, sweep, d, out = self.bachelor("fallback", own_record_ps(SEED_SESSION), helper_works=False)
        self.assertEqual(self.stopped(d), [SEED_SESSION], out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "swept"})
        self.assertEqual([a["method"] for a in self.own(sweep)["sessions"][0]["actions"]], ["presentmon_terminate", "logman_stop"])

    def test_a_session_still_listed_after_both_stops_is_stop_failed(self) -> None:
        _code, sweep, d, out = self.bachelor("stop-failed", own_record_ps(SEED_SESSION), helper_works=False, logman_stop_works=False)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "stop_failed"}, out)

    # --- (b) a live owner is never swept
    def test_an_owner_with_an_equal_creation_instant_is_alive_and_never_swept(self) -> None:
        _code, sweep, d, out = self.bachelor("alive", own_record_ps(SEED_SESSION), hooks=owner_hook(kind="alive"))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_alive"})

    def test_of_two_candidates_only_the_dead_one_is_swept(self) -> None:
        _code, sweep, d, out = self.bachelor("two", own_record_ps(SEED_SESSION) + own_record_ps(LIVE_SESSION, owner_pid=LIVE_PID),
                                             hooks=owner_hook(pid=LIVE_PID, kind="alive", counter="liveReads"), sessions=BACHELOR_SESSIONS + (LIVE_SESSION,))
        self.assertEqual(self.terminated_names(self.calls(d)), [SEED_SESSION], out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "swept", LIVE_SESSION: "owner_alive"})

    def test_a_marker_naming_the_dead_owner_vetoes_the_sweep(self) -> None:
        _code, sweep, d, out = self.bachelor("marker-owner", own_record_ps(SEED_SESSION) + marker_ps("other-job", str(DEAD_PID)))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "agent_marker_names_owner"})

    def test_an_unresolved_marker_skips_the_phase(self) -> None:
        for name, setup in (("tmp", marker_ps(raw="{}", file_name="other.started.json.0123456789abcdef0123456789abcdef.tmp")),
                            ("garbled", marker_ps(raw="{not json", file_name="other.started.json"))):
            _code, sweep, d, out = self.bachelor("unresolved-" + name, own_record_ps(SEED_SESSION) + setup)
            self.assert_untouched(sweep, d, out)
            self.assertEqual(self.own(sweep)["skippedReason"], "agent_markers_unresolved", name)

    def test_no_marker_naming_this_job_skips_the_phase(self) -> None:
        _code, sweep, d, out = self.run_start("unverified", sessions=BACHELOR_SESSIONS, root_setup=own_record_ps(SEED_SESSION) + marker_ps("other-job", "12345"),
                                              cim_hook=SELF_ROW_HOOK, others=BACHELOR_OTHERS, start_times={195968: None}, processes=BACHELOR_PROCESSES)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.own(sweep)["skippedReason"], "agent_root_unverified")

    def test_an_unreadable_marker_folder_skips_the_phase(self) -> None:
        _code, sweep, d, out = self.run_start("no-running", sessions=BACHELOR_SESSIONS, root_setup=own_record_ps(SEED_SESSION) + "Remove-Item -LiteralPath (Join-Path $Root 'running')\n",
                                              cim_hook=SELF_ROW_HOOK, others=BACHELOR_OTHERS, start_times={195968: None}, processes=BACHELOR_PROCESSES)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.own(sweep)["skippedReason"], "agent_markers_unreadable")

    def test_a_young_record_is_never_swept(self) -> None:
        _code, sweep, d, out = self.bachelor("young", own_record_ps(SEED_SESSION, age_seconds=30))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_too_young"})

    def test_a_record_stamped_in_the_future_is_never_swept(self) -> None:
        _code, sweep, d, out = self.bachelor("future", own_record_ps(SEED_SESSION, age_seconds=-3600))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_time_after_now"})

    def test_an_unreadable_owner_liveness_is_never_swept(self) -> None:
        for kind in ("throws", "null", "two"):
            _code, sweep, d, out = self.bachelor("liveness-" + kind, own_record_ps(SEED_SESSION), hooks=owner_hook(kind=kind))
            self.assert_untouched(sweep, d, out)
            self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_liveness_unreadable"}, kind)

    def test_an_owner_that_appears_before_the_terminate_aborts_it(self) -> None:
        _code, sweep, d, out = self.bachelor("late-owner", own_record_ps(SEED_SESSION), hooks=owner_hook(alive_from=2))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "aborted_owner_alive"})

    def test_an_owner_that_appears_before_the_logman_stop_aborts_it(self) -> None:
        _code, sweep, d, out = self.bachelor("late-owner-stop", own_record_ps(SEED_SESSION), hooks=owner_hook(alive_from=3), helper_works=False)
        self.assertEqual(self.stopped(d), [], out)
        self.assertEqual(self.terminated_names(self.calls(d)), [SEED_SESSION], "the terminate ran while the owner was still provably gone")
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "aborted_owner_alive"})

    def test_no_record_is_never_swept(self) -> None:
        _code, sweep, d, out = self.bachelor("no-record")
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_absent"})

    def test_a_record_naming_another_session_or_job_is_never_swept(self) -> None:
        soft = "('MLVAttr3-playback-attr-3-cuda-3695f2615b0b-M16-1243-20261205' + [char]0x00AD + '-173335')"
        for name, setup in (("session", own_record_ps(SEED_SESSION, session_field="'MLVAttr3-some-other-job'")),
                            ("job", own_record_ps(SEED_SESSION, job_field="'some-other-job'")),
                            ("soft-hyphen", own_record_ps(SEED_SESSION, session_field=soft))):
            _code, sweep, d, out = self.bachelor("mismatch-" + name, setup)
            self.assert_untouched(sweep, d, out)
            self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_mismatch"}, name)

    def test_an_unreadable_record_is_never_swept(self) -> None:
        for name, setup in (("garbled", own_record_ps(SEED_SESSION, raw="{not json")), ("schema", own_record_ps(SEED_SESSION, schema="mlvapp.presentmon-session-owner.v2")),
                            ("pid", own_record_ps(SEED_SESSION, owner_pid=0)), ("created", own_record_ps(SEED_SESSION, created="yesterday"))):
            _code, sweep, d, out = self.bachelor("unreadable-" + name, setup)
            self.assert_untouched(sweep, d, out)
            self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_unreadable"}, name)

    def test_the_jobs_own_session_is_never_a_candidate(self) -> None:
        _code, sweep, d, out = self.bachelor("own-session", own_record_ps("MLVAttr3-the-new-job"), sessions=("pm2_igs", "MLVAttr3-the-new-job"))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {"MLVAttr3-the-new-job": "own_session"})

    def test_a_name_that_does_not_round_trip_is_never_swept(self) -> None:
        _code, sweep, d, out = self.bachelor("lower", own_record_ps("mlvattr3-old-killed-job"), sessions=("pm2_igs", "mlvattr3-old-killed-job"))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {"mlvattr3-old-killed-job": "session_name_not_reversible"})

    def test_a_failed_first_listing_touches_nothing(self) -> None:
        _code, sweep, d, out = self.bachelor("list-fails", own_record_ps(SEED_SESSION), logman_query_fails=True)
        self.assert_untouched(sweep, d, out)
        own = self.own(sweep)
        self.assertFalse(own["ran"])
        self.assertIn("logman query -ets", own["listError"])
        self.assertEqual(own["listAttempts"], 2)

    # --- (c) foreign names are never swept
    FOREIGN = ("pm2_igs", "PresentMon", "MLVAttr3x-a", "MyMLVAttr3-a", "PresentMon_other", "Circular Kernel Context Logger")

    def foreign_run(self, name: str, text: str | None = None) -> tuple[int, dict, Path, str]:
        decoys = "".join(own_record_ps(n, file_job_id=(n[9:] if len(n) > 9 else n)) for n in self.FOREIGN)
        return self.bachelor(name, decoys, sessions=self.FOREIGN, live_pids=(4242,), text=text)

    def test_foreign_names_are_never_swept(self) -> None:
        _code, sweep, d, out = self.foreign_run("foreign")
        self.assert_untouched(sweep, d, out)
        own = self.own(sweep)
        self.assertTrue(own["ran"], own)
        self.assertEqual(own["sessions"], [], "no foreign name is ever a candidate")
        self.assertEqual(sorted(own["foreignBefore"]), sorted(self.FOREIGN))
        self.assertEqual(own["foreignLost"], [])

    def test_the_stop_wrapper_still_refuses_every_foreign_name(self) -> None:
        stub = write_logman_stub(self.stmp, "exit 0\n")
        names = "', '".join(n for n in self.FOREIGN if n != "PresentMon")
        proc = run_pwsh(["-Command", f"Import-Module '{ps(MODULE)}' -Force\nforeach ($n in @('{names}')) {{ Write-Output ('R=' + (Stop-AttrCudaEtsSession -SessionName $n -LogmanPath '{ps(stub)}').error) }}"])
        lines = [l for l in proc.stdout.splitlines() if l.startswith("R=")]
        self.assertEqual(len(lines), len(self.FOREIGN) - 1, proc.stdout + proc.stderr)
        self.assertTrue(all("refused" in l for l in lines), lines)

    # --- the post-check
    def test_a_foreign_session_lost_during_the_phase_is_recorded(self) -> None:
        _code, sweep, d, out = self.bachelor("collateral", own_record_ps(SEED_SESSION), terminate_also=(SEED_SESSION, "pm2_igs"))
        own = self.own(sweep)
        self.assertEqual(own["foreignLost"], ["pm2_igs"], out)
        self.assertIn(FOREIGN_LOST_TOKEN, own["tokens"])
        self.assertIn("foreignLost=pm2_igs", (d / "trace.log").read_text(encoding="utf-8"))

    # --- the owner record, written by the job before the spawn
    def test_the_job_writes_its_owner_record_before_the_spawn(self) -> None:
        _code, sweep, d, out = self.bachelor("writer", sessions=("pm2_igs",))
        self.assertEqual((d / "spawn-saw.txt").read_text(encoding="ascii").strip(), "present", out)
        record = json.loads((d / "root" / "logs" / "the-new-job.presentmon-owner.json").read_text(encoding="utf-8-sig"))
        probe_pid = int(re.search(r"PROBE_PID=(\d+)", out).group(1))
        self.assertEqual((record["schema"], record["sessionName"], record["jobId"], record["ownerPid"], record["ownerCreatedUtc"]),
                         (OWNER_SCHEMA, "MLVAttr3-the-new-job", "the-new-job", probe_pid, SELF_CREATED))
        self.assertEqual(sweep["ownerRecord"], {"written": True, "error": None})
        self.assertIn("step presentmon-owner-record written=True", (d / "trace.log").read_text(encoding="utf-8"))

    def test_an_unreadable_own_row_writes_no_record_and_still_spawns(self) -> None:
        _code, sweep, d, out = self.run_start("writer-no-row", sessions=("pm2_igs",), root_setup=marker_ps(),
                                              cim_hook="    if ($ClassName -eq 'Win32_Process' -and $want -eq $PID) { Write-Error 'stub denied'; return }\n")
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1, out)
        # r1 adversary A1: no BOUND record is written; the record at the path is an unbound one (no creation instant), which no sweep accepts
        record = json.loads((d / "root" / "logs" / "the-new-job.presentmon-owner.json").read_text(encoding="utf-8-sig"))
        self.assertIsNone(record["ownerCreatedUtc"])
        self.assertFalse(sweep["ownerRecord"]["written"])
        self.assertTrue(sweep["ownerRecord"]["error"].startswith("owner_cim_unreadable"), sweep["ownerRecord"])
        self.assertIn("step presentmon-owner-record written=False", (d / "trace.log").read_text(encoding="utf-8"))

    def test_a_writer_failure_is_recorded_and_the_spawn_still_happens(self) -> None:
        setup = "Remove-Item -LiteralPath (Join-Path $Root 'logs'); Set-Content -LiteralPath (Join-Path $Root 'logs') -Value 'a file'\n"
        _code, sweep, d, out = self.bachelor("writer-fails", setup, sessions=("pm2_igs",))
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1, out)
        self.assertFalse(sweep["ownerRecord"]["written"], sweep)
        self.assertIsNotNone(sweep["ownerRecord"]["error"])

    # --- r1 adversary pass on 5a67a175 (adversary-5a67a175.json): one row per finding, fed its input
    def test_a1_a_job_that_cannot_bind_its_own_row_supersedes_a_stale_record_of_its_name(self) -> None:
        # A1: two incarnations of one job id (same second, or the repeated DST hour); the first wrote a record and died, the second cannot read its own row and spawns under the name
        stale = own_record_ps("MLVAttr3-the-new-job")
        _code, sweep, d, out = self.run_start("a1", sessions=("pm2_igs",), root_setup=marker_ps() + stale,
                                              cim_hook="    if ($ClassName -eq 'Win32_Process' -and $want -eq $PID) { Write-Error 'stub denied'; return }\n")
        record = json.loads((d / "root" / "logs" / "the-new-job.presentmon-owner.json").read_text(encoding="utf-8-sig"))
        probe_pid = int(re.search(r"PROBE_PID=(\d+)", out).group(1))
        self.assertEqual(record["ownerPid"], probe_pid, "the stale record of another incarnation is superseded")
        self.assertIsNone(record["ownerCreatedUtc"], "by an unbound record that no sweep accepts")
        self.assertFalse(sweep["ownerRecord"]["written"])
        self.assertTrue(sweep["ownerRecord"]["unbound"], sweep["ownerRecord"])
        self.assertEqual(len([c for c in self.calls(d) if "--process_name" in c]), 1)

    def test_a1_an_unbound_record_is_never_swept(self) -> None:
        unbound = ("Set-Content -LiteralPath (Join-Path $Root ('logs\\' + " + ps_quote(SEED_SESSION[9:]) + " + '.presentmon-owner.json')) -Encoding utf8 -Value "
                   f"(([ordered]@{{ schema = '{OWNER_SCHEMA}'; sessionName = '{SEED_SESSION}'; jobId = '{SEED_SESSION[9:]}'; ownerPid = {DEAD_PID}; ownerCreatedUtc = $null; "
                   "writtenUtc = (Get-Date).ToUniversalTime().AddSeconds(-600).ToString('o') }) | ConvertTo-Json -Compress)\n")
        _code, sweep, d, out = self.bachelor("a1-unbound", unbound)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_unreadable"})

    def test_a2_a_record_or_marker_wrapped_in_an_array_is_never_accepted(self) -> None:
        wrapped = (f'[{{"schema":"{OWNER_SCHEMA}","sessionName":"{SEED_SESSION}","jobId":"{SEED_SESSION[9:]}","ownerPid":{DEAD_PID},'
                   f'"ownerCreatedUtc":"{OWNER_CREATED}","writtenUtc":"2026-12-07T00:00:00.1234567Z"}}]')
        _code, sweep, d, out = self.bachelor("a2-record", own_record_ps(SEED_SESSION, raw=wrapped))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_unreadable"})
        _code, sweep, d, out = self.run_start("a2-marker", sessions=BACHELOR_SESSIONS, root_setup=own_record_ps(SEED_SESSION) + marker_ps(child_pid="@($PID)"),
                                              cim_hook=SELF_ROW_HOOK, others=BACHELOR_OTHERS, start_times={195968: None}, processes=BACHELOR_PROCESSES)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.own(sweep)["skippedReason"], "agent_markers_unresolved")

    def test_a4_a_failed_listing_after_the_terminate_issues_no_stop_and_is_no_sweep(self) -> None:
        _code, sweep, d, out = self.bachelor("a4", own_record_ps(SEED_SESSION), query_exits={2: 1, 3: 1})
        self.assertEqual(self.terminated_names(self.calls(d)), [SEED_SESSION], out)
        self.assertEqual(self.stopped(d), [], "no logman stop without a listing that shows the session")
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "stop_failed"})
        self.assertIsNotNone(self.own(sweep)["listError"])

    def test_a5_a_listed_name_with_a_space_is_never_a_truncated_candidate(self) -> None:
        _code, sweep, d, out = self.bachelor("a5", own_record_ps(SEED_SESSION), sessions=("pm2_igs", SEED_SESSION + " Extended"))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.own(sweep)["sessions"], [])

    def test_a6_one_bad_record_neither_aborts_the_others_nor_the_post_check(self) -> None:
        a, b, c = SEED_SESSION, LIVE_SESSION, "MLVAttr3-playback-attr-3-cuda-3695f2615b0b-M16-1243-20261206-080000"
        old = (f"Set-Content -LiteralPath (Join-Path $Root ('logs\\' + {ps_quote(b[9:])} + '.presentmon-owner.json')) -Encoding utf8 -Value "
               f"'{{\"schema\":\"{OWNER_SCHEMA}\",\"sessionName\":\"{b}\",\"jobId\":\"{b[9:]}\",\"ownerPid\":{DEAD_PID},\"ownerCreatedUtc\":\"{OWNER_CREATED}\",\"writtenUtc\":\"1958-01-01T00:00:00Z\"}}'\n")
        _code, sweep, d, out = self.bachelor("a6", own_record_ps(a) + old + own_record_ps(c), sessions=("pm2_igs", a, b, c))
        self.assertEqual(self.terminated_names(self.calls(d)), [a, c], out)
        self.assertEqual(self.verdicts(sweep), {a: "swept", b: "owner_record_unreadable", c: "swept"})
        self.assertIsNone(self.own(sweep)["error"])
        self.assertEqual(self.own(sweep)["foreignLost"], [])

    def test_a7_the_phase_starts_no_candidate_past_its_time_budget(self) -> None:
        _code, sweep, d, out = self.bachelor("a7", "$presentMonOwnPhaseBudgetSeconds = 0\n" + own_record_ps(SEED_SESSION))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "deferred_time_budget"})

    def test_a8_a_live_candidate_lost_to_another_candidates_stop_is_recorded(self) -> None:
        _code, sweep, d, out = self.bachelor("a8", own_record_ps(SEED_SESSION) + own_record_ps(LIVE_SESSION, owner_pid=LIVE_PID),
                                             hooks=owner_hook(pid=LIVE_PID, kind="alive", counter="liveReads"), sessions=BACHELOR_SESSIONS + (LIVE_SESSION,),
                                             terminate_also=(SEED_SESSION, LIVE_SESSION))
        own = self.own(sweep)
        self.assertIn(LIVE_SESSION, own["foreignLost"], out)
        self.assertIn(FOREIGN_LOST_TOKEN, own["tokens"])

    def test_a9_a_marker_published_after_the_census_vetoes_the_terminate(self) -> None:
        late = (f"    if ($ClassName -eq 'Win32_Process' -and $want -eq {DEAD_PID}) {{ $global:ownerReads = 1 + [int]$global:ownerReads; "
                f"if ($global:ownerReads -eq 1) {{ Set-Content -LiteralPath (Join-Path $Root 'running\\late.started.json') -Encoding utf8 -Value '{{\"jobId\":\"late\",\"phase\":\"launched\",\"childPid\":{DEAD_PID}}}' }}; return }}\n")
        _code, sweep, d, out = self.bachelor("a9", own_record_ps(SEED_SESSION), hooks=late)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "aborted_agent_marker_names_owner"})

    def test_a10_every_lost_foreign_session_is_counted(self) -> None:
        many = tuple(f"Foreign{i:02d}" for i in range(1, 22))
        _code, sweep, d, out = self.bachelor("a10", own_record_ps(SEED_SESSION), sessions=many + (SEED_SESSION,), terminate_also=(SEED_SESSION, " ".join(many)))
        own = self.own(sweep)
        self.assertEqual(sorted(own["foreignLost"]), sorted(many), out)
        self.assertEqual(own["foreignLostCount"], 21)

    # --- r1 adversary pass 2 on 601159f4 (adversary-601159f4.json)
    def test_p2_a1_an_undeletable_stale_record_moves_this_capture_to_a_name_of_its_own(self) -> None:
        hold = ("$global:mlvHold = [IO.File]::Open((Join-Path $Root 'logs\\the-new-job.presentmon-owner.json'), [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)\n")
        _code, sweep, d, out = self.run_start("p2a1", sessions=("pm2_igs",), root_setup=marker_ps() + own_record_ps("MLVAttr3-the-new-job") + hold,
                                              cim_hook="    if ($ClassName -eq 'Win32_Process' -and $want -eq $PID) { Write-Error 'stub denied'; return }\n")
        probe_pid = int(re.search(r"PROBE_PID=(\d+)", out).group(1))
        spawn = [c for c in self.calls(d) if "--process_name" in c]
        self.assertEqual(len(spawn), 1, out)
        self.assertIn(f"--session_name MLVAttr3-the-new-job-p{probe_pid} ", spawn[0] + " ")
        self.assertTrue(sweep["ownerRecord"]["sessionRenamed"], sweep["ownerRecord"])

    def test_p2_a4_a_marker_published_during_the_rechecks_own_reads_vetoes(self) -> None:
        late = (f"    if ($ClassName -eq 'Win32_Process' -and $want -eq {DEAD_PID}) {{ $global:ownerReads = 1 + [int]$global:ownerReads; "
                f"if ($global:ownerReads -eq 2) {{ Set-Content -LiteralPath (Join-Path $Root 'running\\late.started.json') -Encoding utf8 -Value '{{\"jobId\":\"late\",\"phase\":\"launched\",\"childPid\":{DEAD_PID}}}' }}; return }}\n")
        _code, sweep, d, out = self.bachelor("p2a4", own_record_ps(SEED_SESSION), hooks=late)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "aborted_agent_marker_names_owner"})

    def test_p2_a5_a_marker_bound_to_another_job_or_with_a_duplicated_child_is_unresolved(self) -> None:
        other = ("Set-Content -LiteralPath (Join-Path $Root 'running\\other.started.json') -Encoding utf8 -Value "
                 "('{\"schema\":\"mlvapp.agent.started.v1\",\"jobId\":\"different\",\"phase\":\"launched\",\"childPid\":' + $PID + '}')\n")
        for name, setup in (("other-job", other),
                            ("dup-child", marker_ps() + marker_ps(raw=f"{{\"jobId\":\"late\",\"phase\":\"launched\",\"childPid\":{DEAD_PID},\"childPid\":null}}", file_name="late.started.json"))):
            _code, sweep, d, out = self.run_start("p2a5-" + name, sessions=BACHELOR_SESSIONS, root_setup=own_record_ps(SEED_SESSION) + setup, cim_hook=SELF_ROW_HOOK,
                                                  others=BACHELOR_OTHERS, start_times={195968: None}, processes=BACHELOR_PROCESSES)
            self.assert_untouched(sweep, d, out)
            self.assertEqual(self.own(sweep)["skippedReason"], "agent_markers_unresolved", name)

    def test_p2_a6_a_duplicated_owner_pid_or_an_offset_instant_is_never_accepted(self) -> None:
        dup = (f'{{"schema":"{OWNER_SCHEMA}","sessionName":"{SEED_SESSION}","jobId":"{SEED_SESSION[9:]}","ownerPid":41412,"ownerPid":{DEAD_PID},'
               f'"ownerCreatedUtc":"{OWNER_CREATED}","writtenUtc":"2026-12-07T00:00:00.1234567Z"}}')
        offset = (f'{{"schema":"{OWNER_SCHEMA}","sessionName":"{SEED_SESSION}","jobId":"{SEED_SESSION[9:]}","ownerPid":{DEAD_PID},'
                  f'"ownerCreatedUtc":"2026-12-05T17:33:35.123+00:00","writtenUtc":"2026-12-07T00:00:00.1234567Z"}}')
        for name, raw in (("dup", dup), ("offset", offset)):
            _code, sweep, d, out = self.bachelor("p2a6-" + name, own_record_ps(SEED_SESSION, raw=raw))
            self.assert_untouched(sweep, d, out)
            self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_unreadable"}, name)

    def test_p2_a7_an_empty_successful_listing_is_no_proof_of_a_sweep(self) -> None:
        _code, sweep, d, out = self.bachelor("p2a7", own_record_ps(SEED_SESSION), helper_works=False, query_empty=(2,))
        self.assertEqual(self.stopped(d), [], out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "stop_failed"})

    def test_p2_a8_a_candidate_another_stop_took_is_lost_not_swept(self) -> None:
        b = LIVE_SESSION
        _code, sweep, d, out = self.bachelor("p2a8", own_record_ps(SEED_SESSION) + own_record_ps(b, owner_pid=LIVE_PID), sessions=BACHELOR_SESSIONS + (b,),
                                             terminate_also=(SEED_SESSION, b))
        self.assertEqual(self.terminated_names(self.calls(d)), [SEED_SESSION], out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "swept", b: "vanished_before_action"})
        self.assertIn(b, self.own(sweep)["foreignLost"])

    # --- r1 adversary pass 3 on 85745046 (adversary-85745046.json), fixed in r2: one row per finding, fed its input
    def test_p3_a1_an_escaped_duplicate_owner_pid_is_never_accepted(self) -> None:
        # A1: "owner\u0050id" decodes to a second ownerPid that the raw-text key count never saw; ConvertFrom-Json kept the substituted, absent pid 31337
        raw = (f'{{"schema":"{OWNER_SCHEMA}","sessionName":"{SEED_SESSION}","jobId":"{SEED_SESSION[9:]}","ownerPid":{LIVE_PID},"owner\\u0050id":{DEAD_PID},'
               f'"ownerCreatedUtc":"{OWNER_CREATED}","writtenUtc":"2026-12-07T00:00:00.1234567Z"}}')
        _code, sweep, d, out = self.bachelor("p3a1", own_record_ps(SEED_SESSION, raw=raw), hooks=owner_hook(pid=LIVE_PID, kind="alive", counter="liveReads"))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_unreadable"})

    def test_p3_a1_an_escaped_duplicate_marker_key_is_unresolved(self) -> None:
        # A1 sibling: "child\u0050id":null and "ph\u0061se" replaced the launched marker's childPid and phase, which dropped the owner veto
        late = marker_ps(raw=f'{{"jobId":"late","phase":"launched","childPid":{DEAD_PID},"child\\u0050id":null,"ph\\u0061se":"admission-wait"}}', file_name="late.started.json")
        _code, sweep, d, out = self.bachelor("p3a1-marker", own_record_ps(SEED_SESSION) + late)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.own(sweep)["skippedReason"], "agent_markers_unresolved")

    def test_p3_a1_an_escaped_backslash_before_a_u_in_a_marker_path_is_no_escape(self) -> None:
        # the agent's markers carry Windows paths: C:\\users is an escaped backslash, not a \u escape, so the marker still resolves (and still vetoes its child)
        late = marker_ps(raw=f'{{"jobId":"late","phase":"launched","childPid":{DEAD_PID},"outFile":"C:\\\\users\\\\x.txt"}}', file_name="late.started.json")
        _code, sweep, d, out = self.bachelor("p3a1-path", own_record_ps(SEED_SESSION) + late)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "agent_marker_names_owner"})

    def test_p3_a2_timestamps_nested_in_another_object_are_never_accepted(self) -> None:
        # A2: the two instants sat in a nested object; the text regexes found them and the live owner's other instant read as a reused pid
        raw = (f'{{"schema":"{OWNER_SCHEMA}","sessionName":"{SEED_SESSION}","jobId":"{SEED_SESSION[9:]}","ownerPid":{LIVE_PID},'
               f'"extra":{{"ownerCreatedUtc":"{OWNER_CREATED}","writtenUtc":"2026-12-07T00:00:00.1234567Z"}}}}')
        live = (f"    if ($ClassName -eq 'Win32_Process' -and $want -eq {LIVE_PID}) {{ [pscustomobject]@{{ ProcessId = {LIVE_PID}; Name = 'pwsh.exe'; ParentProcessId = 1; "
                f"CreationDate = [DateTimeOffset]::Parse('{SELF_CREATED}') }}; return }}\n")
        _code, sweep, d, out = self.bachelor("p3a2", own_record_ps(SEED_SESSION, raw=raw), hooks=live)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_unreadable"})

    def test_p3_a2_a_record_with_an_extra_or_reordered_field_is_never_accepted(self) -> None:
        extra = (f'{{"schema":"{OWNER_SCHEMA}","sessionName":"{SEED_SESSION}","jobId":"{SEED_SESSION[9:]}","ownerPid":{DEAD_PID},'
                 f'"ownerCreatedUtc":"{OWNER_CREATED}","writtenUtc":"2026-12-07T00:00:00.1234567Z","ownerPid2":1}}')
        spaced = (f'{{"schema": "{OWNER_SCHEMA}", "sessionName": "{SEED_SESSION}", "jobId": "{SEED_SESSION[9:]}", "ownerPid": {DEAD_PID}, '
                  f'"ownerCreatedUtc": "{OWNER_CREATED}", "writtenUtc": "2026-12-07T00:00:00.1234567Z"}}')
        for name, raw in (("extra", extra), ("spaced", spaced)):
            _code, sweep, d, out = self.bachelor("p3a2-" + name, own_record_ps(SEED_SESSION, raw=raw))
            self.assert_untouched(sweep, d, out)
            self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "owner_record_unreadable"}, name)

    def test_p3_a3_a_marker_with_no_known_phase_and_no_child_is_unresolved(self) -> None:
        # A3: a null, missing, non-string, unknown or differently cased phase with no childPid used to read as a resolved pre-launch marker
        for name, raw in (("null", '{"jobId":"late","phase":null,"childPid":null}'), ("missing", '{"jobId":"late"}'), ("bool", '{"jobId":"late","phase":true,"childPid":null}'),
                          ("unknown", '{"jobId":"late","phase":"unknown","childPid":null}'), ("upper", '{"jobId":"late","phase":"LAUNCHED","childPid":null}')):
            _code, sweep, d, out = self.bachelor("p3a3-" + name, own_record_ps(SEED_SESSION) + marker_ps(raw=raw, file_name="late.started.json"))
            self.assert_untouched(sweep, d, out)
            self.assertEqual(self.own(sweep)["skippedReason"], "agent_markers_unresolved", name)

    def test_p3_a3_the_agents_pre_launch_markers_still_resolve(self) -> None:
        # the agent's own admission-wait and launching markers (childPid null) are resolved: the phase still runs and sweeps the dead job's session
        for phase in ("admission-wait", "launching"):
            raw = f'{{"schema":"mlvapp.agent.started.v1","jobId":"late","phase":"{phase}","status":"{phase}","childPid":null}}'
            _code, sweep, d, out = self.bachelor("p3a3-ok-" + phase, own_record_ps(SEED_SESSION) + marker_ps(raw=raw, file_name="late.started.json"))
            self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "swept"}, phase + out)

    def test_p3_a4_a_backward_wall_clock_step_never_extends_the_time_budget(self) -> None:
        # A4: budget 5 s; the first owner read takes 6 s of real time, then the wall clock steps back 5.9 s. The wall clock still reads after the phase start but says well under
        # 5 s have passed; only a monotonic clock sees the 6 s
        clock = ("function global:Get-Date { $r = Microsoft.PowerShell.Utility\\Get-Date @args; "
                 "if ($args.Count -eq 0 -and $null -ne $global:mlvClockBack) { $r = $r - $global:mlvClockBack }; $r }\n"
                 "$presentMonOwnPhaseBudgetSeconds = 5\n")
        hook = (f"    if ($ClassName -eq 'Win32_Process' -and $want -eq {DEAD_PID}) {{ $global:ownerReads = 1 + [int]$global:ownerReads; "
                "if ($global:ownerReads -eq 1) { [System.Threading.Thread]::Sleep(6000); $global:mlvClockBack = [TimeSpan]::FromMilliseconds(5900) }; return }\n")
        _code, sweep, d, out = self.bachelor("p3a4", clock + own_record_ps(SEED_SESSION), hooks=hook)
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "deferred_time_budget"})

    def test_p3_a4_timing_sweep_the_budget_over_monotonic_elapsed_and_wall_steps(self) -> None:
        # TIMING-BOUND-SWEEP: the budget check alone, on a fake monotonic clock (an object with Elapsed) and a fake wall clock (Get-Date shifted by a step), no real sleeps.
        # Budgets 0, 1, 2, 15, 29, 30 s x monotonic elapsed 0..40 s in 0.25 s steps x wall steps 0, 0.5 s, 5 s, 20 s, 1 h back and 1 h forward: time is left iff elapsed < budget
        fns = ps_function(TEMPLATE, "Get-PresentMonOwnPhaseElapsedSecond") + ps_function(TEMPLATE, "Test-PresentMonOwnPhaseBudgetLeft")
        script = self.stmp / "budget-sweep.ps1"
        script.write_text(fns + (
            "function global:Get-Date { $r = Microsoft.PowerShell.Utility\\Get-Date @args; if ($args.Count -eq 0 -and $null -ne $global:mlvClockBack) { $r = $r - $global:mlvClockBack }; $r }\n"
            "$bad = @(); $n = 0\n"
            "foreach ($budget in @(0, 1, 2, 15, 29, 30)) { foreach ($step in 0..160) { $elapsed = $step * 0.25\n"
            "  foreach ($backSec in @(0, 0.5, 5, 20, 3600, -3600)) {\n"
            "    $global:mlvClockBack = [TimeSpan]::FromSeconds($backSec)\n"
            "    $got = Test-PresentMonOwnPhaseBudgetLeft ([pscustomobject]@{ Elapsed = [TimeSpan]::FromSeconds($elapsed) }) $budget\n"
            "    $n++\n"
            "    if ($got -ne ($elapsed -lt $budget)) { $bad += \"budget=$budget elapsed=$elapsed back=$backSec got=$got\" } } } }\n"
            "foreach ($c in @($null, [pscustomobject]@{ Elapsed = $null }, [pscustomobject]@{ Elapsed = 'x' }, [pscustomobject]@{ Elapsed = [TimeSpan]::FromSeconds(-1) })) {\n"
            "  $n++; if (Test-PresentMonOwnPhaseBudgetLeft $c 30) { $bad += 'an unreadable or negative clock read as time left' } }\n"
            "Write-Output \"POINTS=$n\"\nWrite-Output \"BADCOUNT=$($bad.Count)\"\nWrite-Output ('BAD=' + (@($bad | Select-Object -First 5) -join ' | '))\n"), encoding="utf-8")
        proc = run_pwsh(["-File", str(script)])
        out = proc.stdout + proc.stderr
        self.assertIn("POINTS=5800", out)
        self.assertIn("BADCOUNT=0", out)

    def test_p3_a4_the_phase_clock_is_a_running_stopwatch_spliced_into_the_job(self) -> None:
        proc = run_pwsh(["-Command", f"Import-Module '{ps(MODULE)}' -Force\n$c = Start-AttrCudaMonotonicClock\n"
                         "Write-Output ('TYPE=' + $c.GetType().FullName + ' RUNNING=' + $c.IsRunning)"])
        self.assertIn("TYPE=System.Diagnostics.Stopwatch RUNNING=True", proc.stdout, proc.stdout + proc.stderr)
        self.assertIn("'Start-AttrCudaMonotonicClock'", _slice(TEMPLATE, "$embeddedFunctions = $embeddedFunctions + \"`r`n# UM-PRESENTMON-ORPHAN-SWEEP-1 >>>", "# UM-PRESENTMON-ORPHAN-SWEEP-1 <<<\""))
        self.assertIn("$phaseClock = Start-AttrCudaMonotonicClock", TEMPLATE)

    def test_p3_a5_a_failed_service_census_is_no_lost_service(self) -> None:
        # A5: the post-check census threw and read as an empty census, which fabricated PRESENTMON_SWEEP_FOREIGN_SESSION_LOST for the still-alive service 195968
        for which, fail_at in (("after", 2), ("before", 1)):
            census = ("$global:mlvInnerGetProcess = ${function:Get-Process}\n"
                      "function Get-Process { [CmdletBinding()] param([string[]]$Name, [int[]]$Id) "
                      "if ($Name -contains 'PresentMonService') { $global:mlvIntelCensus = 1 + [int]$global:mlvIntelCensus; "
                      f"if ($global:mlvIntelCensus -eq {fail_at}) {{ throw [System.InvalidOperationException]::new('process census unavailable') }} }}; "
                      "& $global:mlvInnerGetProcess @PSBoundParameters }\n")
            _code, sweep, d, out = self.bachelor("p3a5-" + which, own_record_ps(SEED_SESSION) + census)
            own = self.own(sweep)
            self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "swept"}, which + out)
            self.assertNotIn(FOREIGN_LOST_TOKEN, own["tokens"], which)
            self.assertEqual(own["intelCensusError"], which + "_census_failed", which)
            self.assertEqual(own["foreignLost"], [], which)

    def test_p3_a5_a_service_that_really_disappears_is_still_recorded(self) -> None:
        # the census works both times and the service is gone afterwards: the loss is real and still carries the token
        census = ("$global:mlvInnerGetProcess = ${function:Get-Process}\n"
                  "function Get-Process { [CmdletBinding()] param([string[]]$Name, [int[]]$Id) "
                  "if ($Name -contains 'PresentMonService') { $global:mlvIntelCensus = 1 + [int]$global:mlvIntelCensus; if ($global:mlvIntelCensus -ge 2) { return } }; "
                  "& $global:mlvInnerGetProcess @PSBoundParameters }\n")
        _code, sweep, d, out = self.bachelor("p3a5-gone", own_record_ps(SEED_SESSION) + census)
        own = self.own(sweep)
        self.assertEqual((own["intelServicePidsBefore"], own["intelServicePidsAfter"]), ([195968], []), out)
        self.assertIsNone(own["intelCensusError"])
        self.assertIn(FOREIGN_LOST_TOKEN, own["tokens"])

    # --- r2 adversary pass 4 on 3b58b6e8 (adversary-3b58b6e8.json): RED rows before r3 fixes
    def test_p4_a2_a_marker_with_zero_width_phase_or_duplicate_schema_is_unresolved(self) -> None:
        # A2: -ccontains ignored U+200B in phase while ordinal 'launched' differed, and duplicate schema keys were unchecked
        for name, raw in (
            ("zero-width", '{"jobId":"late","phase":"laun\u200bched","childPid":null}'),
            ("dup-schema", '{"jobId":"late","schema":"mlvapp.agent.started.v1","schema":"bogus","phase":"launching","childPid":null}'),
        ):
            _code, sweep, d, out = self.bachelor("p4a2-" + name, own_record_ps(SEED_SESSION) + marker_ps(raw=raw, file_name="late.started.json"))
            self.assert_untouched(sweep, d, out)
            self.assertEqual(self.own(sweep)["skippedReason"], "agent_markers_unresolved", name)

    def test_p4_a2_marker_phase_differential_oracle(self) -> None:
        # Differential check of Get-PresentMonAgentMarkerState against the exact phase set {"admission-wait", "launching", "launched"}
        exact_prelaunch = {"admission-wait", "launching"}
        candidates = (
            "admission-wait",
            "launching",
            "laun\u200bched",
            "laun\u00adched",
            "\ufefflaunched",
            "launching ",
            "LAUNCHED",
            "admission\u200b-wait",
        )
        fns = ps_function(TEMPLATE, "Test-PresentMonOrdinalText") + ps_function(TEMPLATE, "Get-PresentMonMarkerTopLevelKeyState") + ps_function(TEMPLATE, "Get-PresentMonAgentMarkerState")
        for idx, phase in enumerate(candidates):
            d = self.stmp / f"p4a2-oracle-{idx}"
            root = d / "root"
            (root / "running").mkdir(parents=True)
            (root / "running" / "late.started.json").write_text(json.dumps({"jobId": "late", "phase": phase, "childPid": None}, ensure_ascii=False), encoding="utf-8")
            script = d / "probe.ps1"
            script.write_text(
                f"Import-Module '{ps(MODULE)}' -Force\n"
                f"$Root = '{ps(root)}'\n"
                + fns + "\n"
                "Set-Content -LiteralPath (Join-Path $Root 'running\\this.started.json') -Encoding utf8 -Value ('{\"jobId\":\"this\",\"phase\":\"launched\",\"childPid\":' + $PID + '}')\n"
                "$s = Get-PresentMonAgentMarkerState\n"
                "Write-Output ('SKIP=' + [string]$s['skippedReason'])\n",
                encoding="utf-8",
            )
            proc = run_pwsh(["-File", str(script)])
            out = proc.stdout + proc.stderr
            self.assertEqual(proc.returncode, 0, out)
            expected = "SKIP=" if phase in exact_prelaunch else "SKIP=agent_markers_unresolved"
            self.assertIn(expected, out.splitlines(), (phase, out))

    def test_p4_a3_a_kelvin_sign_session_name_is_not_reversible(self) -> None:
        # A3: U+212A (Kelvin sign) passed Get-PresentMonSessionName's case-insensitive regex and Test-PresentMonOrdinalText round-trip
        kelvin_session = "MLVAttr3-job-\u212a"
        listing_override = (
            "function Get-AttrCudaEtsSessionListing { param([string]$LogmanPath = '', [int]$TimeoutSeconds = 15) "
            "$kName = 'MLVAttr3-job-' + [char]0x212A; "
            f"$txt = \"{LOGMAN_HEADER.replace(chr(10), '`n')}\" + \"pm2_igs                                 Trace                         Running`n\" + "
            "($kName.PadRight(40) + \"Trace                         Running`n\") + \"`nThe command completed successfully.`n\"; "
            "[ordered]@{ exitCode = 0; text = $txt; timedOut = $false; error = $null } }\n"
        )
        _code, sweep, d, out = self.bachelor("p4a3-kelvin", own_record_ps(kelvin_session) + listing_override, sessions=("pm2_igs",))
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.verdicts(sweep), {kelvin_session: "session_name_not_reversible"})

    def test_p4_a3_session_name_ascii_differential_oracle(self) -> None:
        # Differential check of Get-PresentMonOwnSessionVerdict reversibility gate against exact ASCII ^MLVAttr3-[A-Za-z0-9_-]{1,119}$
        names = (
            "MLVAttr3-job-1",
            "MLVAttr3-job-K",
            "MLVAttr3-job-\u212a",
            "MLVAttr3-job-\u017f",
            "MLVAttr3-job-\u00ad1",
            "MLVAttr3-job-!",
            "MLVAttr3-" + ("a" * 120),
            "MLVAttr3-",
            "mlvattr3-job-1",
        )
        fns = (
            ps_function(TEMPLATE, "Get-PresentMonSessionName")
            + ps_function(TEMPLATE, "Test-PresentMonOrdinalText")
            + ps_function(TEMPLATE, "Test-PresentMonIdentityText")
            + ps_function(TEMPLATE, "ConvertTo-PresentMonUtcInstant")
            + ps_function(TEMPLATE, "ConvertTo-PresentMonOwnerRecordUtc")
            + ps_function(TEMPLATE, "Get-PresentMonOwnSessionVerdict")
        )
        d = self.stmp / "p4a3-oracle"
        root = d / "root"
        (root / "logs").mkdir(parents=True)
        script = d / "probe.ps1"
        arr = ", ".join(ps_quote(n) for n in names)
        script.write_text(
            "[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            f"$Root = '{ps(root)}'\n"
            + fns + "\n"
            f"foreach ($n in @({arr})) {{ $v = Get-PresentMonOwnSessionVerdict -Name $n -ChildPids @(); Write-Output ('V=' + $n + '::' + $v['verdict']) }}\n",
            encoding="utf-8",
        )
        proc = run_pwsh(["-File", str(script)])
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        got = dict(line[2:].split("::", 1) for line in out.splitlines() if line.startswith("V="))
        for n in names:
            is_valid = bool(re.fullmatch(r"MLVAttr3-[A-Za-z0-9_-]{1,119}", n))
            if is_valid:
                self.assertEqual(got[n], "owner_record_absent", (n, got))
            else:
                self.assertEqual(got[n], "session_name_not_reversible", (n, got))

    def test_p4_a4_a_replacement_incarnation_during_recheck_aborts_before_terminate_and_stop(self) -> None:
        # A4: during the recheck's CIM read for DEAD_PID, a replacement incarnation reuses SEED_SESSION's jobId, publishes a new bound record for 41414 and a marker for 41414
        for mode, helper_works, read_at in (("terminate", True, 2), ("stop", False, 3)):
            seed_job = SEED_SESSION[9:]
            replacement = (
                f"    if ($ClassName -eq 'Win32_Process' -and $want -eq {DEAD_PID}) {{ $global:rReads = 1 + [int]$global:rReads; "
                f"if ($global:rReads -eq {read_at}) {{ "
                f"$newRec = ([ordered]@{{ schema = '{OWNER_SCHEMA}'; sessionName = '{SEED_SESSION}'; jobId = '{seed_job}'; ownerPid = 41414; "
                f"ownerCreatedUtc = '{OWNER_CREATED}'; writtenUtc = (Get-Date).ToUniversalTime().ToString('o') }}) | ConvertTo-Json -Compress; "
                f"Set-Content -LiteralPath (Join-Path $Root 'logs\\{seed_job}.presentmon-owner.json') -Encoding utf8 -NoNewline -Value $newRec; "
                f"Set-Content -LiteralPath (Join-Path $Root 'running\\replacement.started.json') -Encoding utf8 -Value '{{\"jobId\":\"replacement\",\"phase\":\"launched\",\"childPid\":41414}}' }}; "
                "return }\n"
            )
            _code, sweep, d, out = self.bachelor("p4a4-" + mode, own_record_ps(SEED_SESSION), hooks=replacement, helper_works=helper_works)
            if helper_works:
                self.assert_untouched(sweep, d, out)
            else:
                self.assertEqual(self.terminated_names(self.calls(d)), [SEED_SESSION], out)
                self.assertEqual(self.stopped(d), [], out)
            self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "aborted_owner_record_changed"}, (mode, out))

    def test_p4_a6_a_header_and_rule_only_listing_is_unusable(self) -> None:
        # A6: exit 0 with header + 79 dashes only (no rows, no blank line, no footer) must be treated as unusable, never absent/swept/foreignLost
        _code, sweep, d, out = self.bachelor("p4a6-verify", own_record_ps(SEED_SESSION), helper_works=False, query_header_only=(2, 3))
        own = self.own(sweep)
        self.assertEqual(self.stopped(d), [], out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "stop_failed"}, out)
        self.assertIsNotNone(own["listError"], out)
        self.assertEqual(own["foreignLost"], [], out)
        self.assertNotIn(FOREIGN_LOST_TOKEN, own["tokens"], out)

        _code, sweep_init, d_init, out_init = self.bachelor("p4a6-init", own_record_ps(SEED_SESSION), query_header_only=(1,))
        self.assert_untouched(sweep_init, d_init, out_init)
        self.assertFalse(self.own(sweep_init)["ran"], out_init)
        self.assertIsNotNone(self.own(sweep_init)["listError"], out_init)

    def test_p4_a6_listing_usable_frames_differential_check(self) -> None:
        cases = (
            ("", False),
            (LOGMAN_HEADER, False),
            (LOGMAN_HEADER.rstrip(), False),
            (LOGMAN_HEADER + "pm2_igs                                 Trace                         Running\n", False),
            (LOGMAN_HEADER + "pm2_igs                                 Trace                         Running\n\n", False),
            (LOGMAN_HEADER + LOGMAN_FOOTER, True),
            (listing("pm2_igs", SEED_SESSION), True),
        )
        fn = ps_function(TEMPLATE, "Test-PresentMonEtsListingUsable")
        d = self.stmp / "p4a6-frames"
        d.mkdir(parents=True)
        script = d / "probe.ps1"
        body_lines = [fn]
        for idx, (txt, _exp) in enumerate(cases):
            p = d / f"case_{idx}.txt"
            p.write_text(txt, encoding="utf-8")
            body_lines.append(f"$t = Get-Content -LiteralPath '{ps(p)}' -Raw\n$u = Test-PresentMonEtsListingUsable ([pscustomobject]@{{ error = $null; exitCode = 0; text = $t }})\nWrite-Output \"C{idx}=$u\"")
        script.write_text("\n".join(body_lines), encoding="utf-8")
        proc = run_pwsh(["-File", str(script)])
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        for idx, (_txt, exp) in enumerate(cases):
            self.assertIn(f"C{idx}={exp}", out.splitlines(), (idx, out))

    def test_p4_a8_own_phase_action_errors_are_typed_and_path_free(self) -> None:
        # A8: missing PresentMon exe and missing logman exe on stop used to copy raw .Exception.Message (containing paths) into ownPhase.sessions[].actions[].error
        d = self.stmp / "p4a8-paths"
        root = d / "root"
        (root / "logs").mkdir(parents=True)
        (root / "running").mkdir(parents=True)
        (d / "cache").mkdir(parents=True)
        stub = write_logman_stub(
            d,
            f"$d = '{ps(d)}'\n$a = @($args)\n"
            "if ($a[0] -eq 'query') {\n"
            f"  $text = \"{LOGMAN_HEADER.replace(chr(10), '`n')}\"\n"
            f"  $text += \"{SEED_SESSION + ' '}Trace                         Running`n\"\n"
            f"  $text += \"{'pm2_igs'.ljust(40)}Trace                         Running`n\"\n"
            "  Write-Output ($text + \"`nThe command completed successfully.\"); exit 0\n"
            "}\nexit 1\n",
        )
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            f"$Root = '{ps(root)}'\n"
            f"$Cache = '{ps(d / 'cache')}'\n"
            f"$PresentMonName = '{STUB_EXE}'\n"
            "$PresentMonSessionName = 'MLVAttr3-the-new-job'\n"
            "$presentMonOwnPhaseBudgetSeconds = 30\n"
            "$presentMonLogmanTimeoutSeconds = 5\n"
            f"$presentMonLogmanPath = '{ps(stub)}'\n"
            "function Write-JobTrace([string]$Message) { Add-Content -LiteralPath '" + ps(d / "trace.log") + "' -Value $Message }\n"
            "function Get-Process { [CmdletBinding()] param([string[]]$Name, [int[]]$Id) "
            "if ($Name -contains 'PresentMonService') { return @([pscustomobject]@{ Id = 195968; Name = 'PresentMonService'; StartTime = $null }) }; "
            "@([pscustomobject]@{ Id = 195968; Name = 'PresentMonService'; Path = $null; StartTime = $null }, [pscustomobject]@{ Id = $PID; Name = 'pwsh'; Path = $null; StartTime = (Get-Date).AddMinutes(-5) }) }\n"
            "function Get-CimInstance { [CmdletBinding()] param([string]$ClassName, [string]$Filter, [string[]]$Property) "
            f"if ($ClassName -eq 'Win32_Process' -and $Filter -match 'ProcessId\\s*=\\s*(\\d+)') {{ $global:a8Cim = 1 + [int]$global:a8Cim; if ($global:a8Cim -eq 3) {{ Remove-Item -LiteralPath '{ps(stub)}' -Force -ErrorAction SilentlyContinue }}; return }}; "
            "if ($ClassName -eq 'Win32_Process') { return @([pscustomobject]@{ ProcessId = $PID; CommandLine = 'pwsh'; Name = 'pwsh.exe'; CreationDate = (Get-Date).AddMinutes(-5) }) }; @() }\n"
            + marker_ps()
            + own_record_ps(SEED_SESSION)
            + presentmon_functions(TEMPLATE) + "\n"
            "$sweep = Invoke-PresentMonOrphanSweep\n"
            "Write-Output ('SWEEP=' + ($sweep | ConvertTo-Json -Depth 10 -Compress))\n",
            encoding="utf-8",
        )
        proc = run_pwsh(["-File", str(script)])
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        sweep = json.loads(next(l[6:] for l in proc.stdout.splitlines() if l.startswith("SWEEP=")))
        own = sweep["ownPhase"]
        actions = own["sessions"][0]["actions"]
        self.assertEqual([(a["method"], a["error"]) for a in actions], [("presentmon_terminate", "terminate_failed"), ("logman_stop", "logman_stop_failed")], actions)
        self.assertNotIn(str(d), json.dumps(own), own)
        trace = (d / "trace.log").read_text(encoding="utf-8") if (d / "trace.log").exists() else ""
        self.assertNotIn(str(d), trace, trace)

    # --- Codex K6 pre-review findings (RED rows before final r3 patch)
    def test_k6_1_strict_mode_default_path_reaches_listing_and_handles_optional_marker_properties(self) -> None:
        # Codex K6 #1: Set-StrictMode -Version Latest with NO $presentMonOwnPhaseBudgetSeconds / $presentMonLogmanTimeoutSeconds override and markers missing optional fields
        d = self.stmp / "k6-strict"
        root = d / "root"
        (root / "logs").mkdir(parents=True)
        (root / "running").mkdir(parents=True)
        (d / "cache").mkdir(parents=True)
        (d / "cache" / STUB_EXE).write_text(
            f"@echo off\r\necho %*>>\"{d / 'calls.log'}\"\r\necho %2>>\"{d / 'terminated.txt'}\"\r\nexit /b 0\r\n",
            encoding="ascii",
        )
        (d / "terminated.txt").write_text("", encoding="utf-8")
        (d / "calls.log").write_text("", encoding="utf-8")
        stub = write_logman_stub(
            d,
            f"$d = '{ps(d)}'\n$a = @($args)\n"
            "if ($a[0] -eq 'query') {\n"
            "  $gone = @(Get-Content -LiteralPath (Join-Path $d 'terminated.txt'))\n"
            f"  $text = \"{LOGMAN_HEADER.replace(chr(10), '`n')}\"\n"
            f"  if ($gone -notcontains '{SEED_SESSION}') {{ $text += \"{SEED_SESSION + ' '}Trace                         Running`n\" }}\n"
            f"  $text += \"{'pm2_igs'.ljust(40)}Trace                         Running`n\"\n"
            "  Write-Output ($text + \"`nThe command completed successfully.\"); exit 0\n"
            "}\nexit 0\n",
        )
        # First probe: valid marker + pre-launch marker with missing childPid property under Set-StrictMode -Version Latest and NO budget/timeout override
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            "Set-StrictMode -Version Latest\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            f"$Root = '{ps(root)}'\n"
            f"$Cache = '{ps(d / 'cache')}'\n"
            f"$PresentMonName = '{STUB_EXE}'\n"
            "$PresentMonSessionName = 'MLVAttr3-the-new-job'\n"
            f"$presentMonLogmanPath = '{ps(stub)}'\n"
            "function Write-JobTrace([string]$Message) { }\n"
            "function Get-Process { [CmdletBinding()] param([string[]]$Name, [int[]]$Id) "
            "if ($Name -contains 'PresentMonService') { return @([pscustomobject]@{ Id = 195968; Name = 'PresentMonService'; StartTime = $null }) }; "
            "@([pscustomobject]@{ Id = 195968; Name = 'PresentMonService'; Path = $null; StartTime = $null }, [pscustomobject]@{ Id = $PID; Name = 'pwsh'; Path = $null; StartTime = (Get-Date).AddMinutes(-5) }) }\n"
            "function Get-CimInstance { [CmdletBinding()] param([string]$ClassName, [string]$Filter, [string[]]$Property) "
            "if ($ClassName -eq 'Win32_Process' -and $Filter -match 'ProcessId\\s*=\\s*(\\d+)') { return }; "
            "if ($ClassName -eq 'Win32_Process') { return @([pscustomobject]@{ ProcessId = $PID; CommandLine = 'pwsh'; Name = 'pwsh.exe'; CreationDate = (Get-Date).AddMinutes(-5) }) }; @() }\n"
            + marker_ps()
            + marker_ps(raw='{"jobId":"pre","phase":"launching"}', file_name="pre.started.json")
            + own_record_ps(SEED_SESSION)
            + presentmon_functions(TEMPLATE) + "\n"
            "$sweep = Invoke-PresentMonOrphanSweep\n"
            "Write-Output ('SWEEP=' + ($sweep | ConvertTo-Json -Depth 10 -Compress))\n",
            encoding="utf-8",
        )
        proc = run_pwsh(["-File", str(script)])
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        sweep = json.loads(next(l[6:] for l in proc.stdout.splitlines() if l.startswith("SWEEP=")))
        own = sweep["ownPhase"]
        self.assertTrue(own["ran"], own)
        self.assertIsNone(own["error"], own)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "swept"}, own)

        # Second probe: marker missing jobId property under Set-StrictMode -Version Latest yields agent_markers_unresolved (never phase_failed)
        (root / "running" / "bad.started.json").write_text('{"phase":"launching"}', encoding="utf-8")
        proc2 = run_pwsh(["-File", str(script)])
        out2 = proc2.stdout + proc2.stderr
        self.assertEqual(proc2.returncode, 0, out2)
        sweep2 = json.loads(next(l[6:] for l in proc2.stdout.splitlines() if l.startswith("SWEEP=")))
        self.assertEqual(sweep2["ownPhase"]["skippedReason"], "agent_markers_unresolved", sweep2["ownPhase"])
        self.assertIsNone(sweep2["ownPhase"]["error"], sweep2["ownPhase"])

    def test_k6_2_inconclusive_verification_listing_clears_latest_names_before_next_candidate(self) -> None:
        # Codex K6 #2: stopping A also removes B, and verification listing for A returns unknown (query 2 & 3 fail).
        # Must NOT destructively call terminate on B using stale $latestNames.
        a = SEED_SESSION
        b = LIVE_SESSION
        _code, sweep, d, out = self.bachelor(
            "k6-stale-latest",
            own_record_ps(a) + own_record_ps(b),
            sessions=("pm2_igs", a, b),
            terminate_also=(a, b),
            query_exits={2: 1, 3: 1},
        )
        terminated = self.terminated_names(self.calls(d))
        self.assertEqual(terminated, [a], out)
        self.assertEqual(self.stopped(d), [], out)
        self.assertEqual(self.verdicts(sweep), {a: "stop_failed", b: "vanished_before_action"}, out)

        # If the refresh listing before B is ALSO unusable, B must not be terminated either
        _code2, sweep2, d2, out2 = self.bachelor(
            "k6-stale-latest-unusable",
            own_record_ps(a) + own_record_ps(b),
            sessions=("pm2_igs", a, b),
            terminate_also=(a, b),
            query_exits={2: 1, 3: 1, 4: 1, 5: 1},
        )
        self.assertEqual(self.terminated_names(self.calls(d2)), [a], out2)
        self.assertEqual(self.stopped(d2), [], out2)
        self.assertEqual(self.verdicts(sweep2)[b], "aborted_listing_unusable", out2)

    def test_k6_3_timed_out_terminate_kills_process_tree_emits_timeout_token_and_suppresses_on_unconfirmed(self) -> None:
        # Codex K6 #3: hanging helper spawns a child; timeout must kill the tree (both helper and child), emit terminate_timed_out,
        # and if exit is unconfirmed must suppress fallback logman_stop and further candidates.
        d = self.stmp / "k6-hang"
        root = d / "root"
        (root / "logs").mkdir(parents=True)
        (root / "running").mkdir(parents=True)
        (d / "cache").mkdir(parents=True)
        child_pid_file = d / "child.pid"
        (d / "hang.ps1").write_text(
            f"$c = Start-Process -FilePath '{ps(Path(PWSH))}' -ArgumentList @('-NoProfile','-Command','Start-Sleep -Seconds 120') -PassThru -WindowStyle Hidden\n"
            f"Set-Content -LiteralPath '{ps(child_pid_file)}' -Value $c.Id -Encoding ascii\n"
            "Start-Sleep -Seconds 60\n",
            encoding="utf-8",
        )
        (d / "cache" / STUB_EXE).write_text(
            f'@"{PWSH}" -NoLogo -NoProfile -NonInteractive -File "{d / "hang.ps1"}" %*\r\n',
            encoding="ascii",
        )
        stub = write_logman_stub(
            d,
            f"$text = \"{LOGMAN_HEADER.replace(chr(10), '`n')}\"\n"
            f"$text += \"{SEED_SESSION + ' '}Trace                         Running`n\"\n"
            f"$text += \"{'pm2_igs'.ljust(40)}Trace                         Running`n\"\n"
            "Write-Output ($text + \"`nThe command completed successfully.\"); exit 0\n",
        )
        # Test Invoke-PresentMonOwnSessionTerminate directly with 2s timeout + Get-PresentMonOwnActionError
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            f"$Cache = '{ps(d / 'cache')}'\n"
            f"$PresentMonName = '{STUB_EXE}'\n"
            + presentmon_functions(TEMPLATE) + "\n"
            "$res = Invoke-PresentMonOwnSessionTerminate -SessionName 'MLVAttr3-test' -TimeoutSeconds 2\n"
            "$err = Get-PresentMonOwnActionError 'presentmon_terminate' $res\n"
            "Write-Output ('RES=' + ($res | ConvertTo-Json -Compress))\n"
            "Write-Output ('ERR=' + [string]$err)\n",
            encoding="utf-8",
        )
        proc = run_pwsh(["-File", str(script)])
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        res = json.loads(next(l[4:] for l in proc.stdout.splitlines() if l.startswith("RES=")))
        err_tok = next(l[4:] for l in proc.stdout.splitlines() if l.startswith("ERR="))
        self.assertTrue(res["timedOut"], res)
        self.assertEqual(err_tok, "terminate_timed_out", (res, err_tok))
        self.assertTrue(child_pid_file.exists(), out)
        child_pid = int(child_pid_file.read_text(encoding="ascii").strip())
        # Verify the spawned grandchild was killed with the tree (allow brief OS reap)
        chk = run_pwsh(["-Command", f"$alive = $null; for ($i=0; $i -lt 10; $i++) {{ $alive = Get-Process -Id {child_pid} -ErrorAction SilentlyContinue; if (-not $alive) {{ break }}; Start-Sleep -Milliseconds 200 }}; Write-Output ('ALIVE=' + ($null -ne $alive))"])
        self.assertIn("ALIVE=False", chk.stdout, chk.stdout + chk.stderr)

        # Part B: unconfirmed kill suppresses fallback logman_stop and further candidates
        d2 = self.stmp / "k6-unconfirmed"
        root2 = d2 / "root"
        (root2 / "logs").mkdir(parents=True)
        (root2 / "running").mkdir(parents=True)
        (d2 / "cache").mkdir(parents=True)
        (d2 / "cache" / STUB_EXE).write_text("@echo off\r\nexit /b 0\r\n", encoding="ascii")
        (d2 / "stopped.txt").write_text("", encoding="utf-8")
        stub2 = write_logman_stub(
            d2,
            "$a = @($args)\n"
            "if ($a[0] -eq 'query') {\n"
            f"  $text = \"{LOGMAN_HEADER.replace(chr(10), '`n')}\"\n"
            f"  $text += \"{SEED_SESSION + ' '}Trace                         Running`n\"\n"
            f"  $text += \"{LIVE_SESSION + ' '}Trace                         Running`n\"\n"
            f"  $text += \"{'pm2_igs'.ljust(40)}Trace                         Running`n\"\n"
            "  Write-Output ($text + \"`nThe command completed successfully.\"); exit 0\n"
            "}\n"
            f"if ($a[0] -eq 'stop') {{ Add-Content -LiteralPath '{ps(d2 / 'stopped.txt')}' -Value $a[1]; exit 0 }}\n",
        )
        script2 = d2 / "probe.ps1"
        script2.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            f"$Root = '{ps(root2)}'\n"
            f"$Cache = '{ps(d2 / 'cache')}'\n"
            f"$PresentMonName = '{STUB_EXE}'\n"
            "$PresentMonSessionName = 'MLVAttr3-the-new-job'\n"
            "$presentMonOwnPhaseBudgetSeconds = 30\n"
            "$presentMonLogmanTimeoutSeconds = 5\n"
            f"$presentMonLogmanPath = '{ps(stub2)}'\n"
            "function Write-JobTrace([string]$Message) { }\n"
            "function Wait-AttrCudaChildProcessExit { param($Process, [int]$TimeoutMs = 10000, [int]$KillWaitMs = 2000) try { $Process.Dispose() } catch { }; [pscustomobject]@{ exitCode = $null; timedOut = $true; confirmedExited = $false; error = 'kill_failed' } }\n"
            "function Get-Process { [CmdletBinding()] param([string[]]$Name, [int[]]$Id) "
            "if ($Name -contains 'PresentMonService') { return @([pscustomobject]@{ Id = 195968; Name = 'PresentMonService'; StartTime = $null }) }; "
            "@([pscustomobject]@{ Id = 195968; Name = 'PresentMonService'; Path = $null; StartTime = $null }, [pscustomobject]@{ Id = $PID; Name = 'pwsh'; Path = $null; StartTime = (Get-Date).AddMinutes(-5) }) }\n"
            "function Get-CimInstance { [CmdletBinding()] param([string]$ClassName, [string]$Filter, [string[]]$Property) "
            "if ($ClassName -eq 'Win32_Process' -and $Filter -match 'ProcessId\\s*=\\s*(\\d+)') { return }; "
            "if ($ClassName -eq 'Win32_Process') { return @([pscustomobject]@{ ProcessId = $PID; CommandLine = 'pwsh'; Name = 'pwsh.exe'; CreationDate = (Get-Date).AddMinutes(-5) }) }; @() }\n"
            + marker_ps()
            + own_record_ps(SEED_SESSION)
            + own_record_ps(LIVE_SESSION)
            + presentmon_functions(TEMPLATE) + "\n"
            "$sweep = Invoke-PresentMonOrphanSweep\n"
            "Write-Output ('SWEEP=' + ($sweep | ConvertTo-Json -Depth 10 -Compress))\n",
            encoding="utf-8",
        )
        proc2 = run_pwsh(["-File", str(script2)])
        out2 = proc2.stdout + proc2.stderr
        self.assertEqual(proc2.returncode, 0, out2)
        sweep2 = json.loads(next(l[6:] for l in proc2.stdout.splitlines() if l.startswith("SWEEP=")))
        own2 = sweep2["ownPhase"]
        self.assertEqual((d2 / "stopped.txt").read_text(encoding="utf-8").strip(), "", out2)
        self.assertEqual(len(own2["sessions"]), 1, own2)
        self.assertEqual(own2["sessions"][0]["verdict"], "stop_failed_terminate_unconfirmed", own2)
        self.assertEqual([a["error"] for a in own2["sessions"][0]["actions"]], ["terminate_timed_out_kill_unconfirmed"], own2)

    def test_k6_5_pre_upgrade_orphan_without_owner_record_fails_closed_while_post_upgrade_is_swept(self) -> None:
        # Codex K6 #5: a pre-upgrade Dec 5 orphan (no v1 owner record) must fail closed as owner_record_absent
        # (handled by one-time rollout reap BACHELOR-PRESENTMON-ORPHAN-1), distinct from post-upgrade prevention.
        _code, sweep_pre, d_pre, out_pre = self.bachelor("k6-pre-upgrade", "")
        self.assert_untouched(sweep_pre, d_pre, out_pre)
        self.assertEqual(self.verdicts(sweep_pre), {SEED_SESSION: "owner_record_absent"}, out_pre)
        self.assertEqual(sweep_pre["skippedReason"], "presentmon_process_alive", out_pre)

        # Post-upgrade capture wrote its v1 owner record before spawning: swept before spawn even with Intel service alive
        _code2, sweep_post, d_post, out_post = self.bachelor("k6-post-upgrade", own_record_ps(SEED_SESSION))
        self.assertEqual(self.terminated_names(self.calls(d_post)), [SEED_SESSION], out_post)
        self.assertEqual(self.verdicts(sweep_post), {SEED_SESSION: "swept"}, out_post)

    def test_b1_b2_real_ps51_bachelor_marker_with_nested_phase_and_unicode_escapes_resolves(self) -> None:
        # Gemini Reviewer 3 B1+B2: real ultra-magnus-agent.ps1 markers under PS 5.1 contain nested admission.holderLost[*].phase,
        # leaseRelease.phase, and \u003c/\u003e/\u0026/\u0027 escapes in string values, while top-level \u escapes or duplicate top-level keys remain rejected.
        realistic_ps51_marker = (
            '{"schema":"mlvapp.agent.started.v1","jobId":"other-job","phase":"launched","status":"launched",'
            '"admission":{"holderLost":[{"phase":"pre-launch","why":"slot \\u003cbusy\\u003e \\u0026 retried"}],'
            '"leaseRelease":{"phase":"pre-launch"},"thermal":"65.0 \\u003c 88.0 \\u0027ok\\u0027"},'
            '"childPid":' + str(DEAD_PID) + '}'
        )
        _code, sweep, d, out = self.bachelor(
            "b1b2-ps51-ok",
            own_record_ps(SEED_SESSION) + marker_ps(raw=realistic_ps51_marker, file_name="other-job.started.json"),
        )
        self.assert_untouched(sweep, d, out)
        self.assertEqual(self.own(sweep)["skippedReason"], None, out)
        self.assertEqual(self.verdicts(sweep), {SEED_SESSION: "agent_marker_names_owner"}, out)

        # Also verify a PS 5.1 marker for another unrelated job lets the sweep proceed on SEED_SESSION
        other_pid_marker = realistic_ps51_marker.replace(str(DEAD_PID), "51515")
        _code2, sweep2, d2, out2 = self.bachelor(
            "b1b2-ps51-sweep",
            own_record_ps(SEED_SESSION) + marker_ps(raw=other_pid_marker, file_name="other-job.started.json"),
        )
        self.assertEqual(self.terminated_names(self.calls(d2)), [SEED_SESSION], out2)
        self.assertEqual(self.verdicts(sweep2), {SEED_SESSION: "swept"}, out2)

        # Top-level escaped key ("child\u0050id") and top-level duplicate keys stay rejected
        for bad_name, bad_raw in (
            ("top-u", '{"jobId":"late","phase":"launched","childPid":123,"child\\u0050id":null}'),
            ("top-dup", '{"jobId":"late","phase":"launching","phase":"admission-wait","childPid":null}'),
            ("top-dup-case", '{"jobId":"late","phase":"launching","Phase":"launched","childPid":null}'),
            ("top-backslash-esc", '{"jobId":"late","phase":"launched","x\\/y":1,"childPid":51515}'),
            ("top-backslash-dup", '{"jobId":"late","phase":"launched","a/b":1,"a\\/b":2,"childPid":51515}'),
        ):
            _c, sw, db, ob = self.bachelor("b1b2-bad-" + bad_name, own_record_ps(SEED_SESSION) + marker_ps(raw=bad_raw, file_name="late.started.json"))
            self.assert_untouched(sw, db, ob)
            self.assertEqual(self.own(sw)["skippedReason"], "agent_markers_unresolved", (bad_name, ob))

    def test_k6_final_own_phase_aborted_cleanup_blocks_outer_legacy_sweep(self) -> None:
        # Codex K6 final #1: when ownPhase aborts on unconfirmed cleanup and there is NO Intel PresentMonService blocker,
        # the outer legacy sweep must STILL be suppressed (never proceed to legacy actions / logman stop).
        d = self.stmp / "k6-final-no-intel"
        root = d / "root"
        (root / "logs").mkdir(parents=True)
        (root / "running").mkdir(parents=True)
        (d / "cache").mkdir(parents=True)
        (d / "cache" / STUB_EXE).write_text("@echo off\r\nexit /b 0\r\n", encoding="ascii")
        (d / "stopped.txt").write_text("", encoding="utf-8")
        stub = write_logman_stub(
            d,
            "$a = @($args)\n"
            "if ($a[0] -eq 'query') {\n"
            f"  $text = \"{LOGMAN_HEADER.replace(chr(10), '`n')}\"\n"
            f"  $text += \"{SEED_SESSION + ' '}Trace                         Running`n\"\n"
            f"  $text += \"{'PresentMon'.ljust(40)}Trace                         Running`n\"\n"
            "  Write-Output ($text + \"`nThe command completed successfully.\"); exit 0\n"
            "}\n"
            f"if ($a[0] -eq 'stop') {{ Add-Content -LiteralPath '{ps(d / 'stopped.txt')}' -Value $a[1]; exit 0 }}\n",
        )
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            f"$Root = '{ps(root)}'\n"
            f"$Cache = '{ps(d / 'cache')}'\n"
            f"$PresentMonName = '{STUB_EXE}'\n"
            "$PresentMonSessionName = 'MLVAttr3-the-new-job'\n"
            "$presentMonOwnPhaseBudgetSeconds = 30\n"
            "$presentMonLogmanTimeoutSeconds = 5\n"
            f"$presentMonLogmanPath = '{ps(stub)}'\n"
            "function Write-JobTrace([string]$Message) { }\n"
            "function Wait-AttrCudaChildProcessExit { param($Process, [int]$TimeoutMs = 10000, [int]$KillWaitMs = 2000) try { $Process.Dispose() } catch { }; [pscustomobject]@{ exitCode = $null; timedOut = $true; confirmedExited = $false; error = 'kill_failed' } }\n"
            "function Get-Process { [CmdletBinding()] param([string[]]$Name, [int[]]$Id) "
            "if ($Name -contains 'PresentMonService') { return @() }; "
            "@([pscustomobject]@{ Id = $PID; Name = 'pwsh'; Path = $null; StartTime = (Get-Date).AddMinutes(-5) }) }\n"
            "function Get-CimInstance { [CmdletBinding()] param([string]$ClassName, [string]$Filter, [string[]]$Property) "
            "if ($ClassName -eq 'Win32_Process' -and $Filter -match 'ProcessId\\s*=\\s*(\\d+)') { return }; "
            "if ($ClassName -eq 'Win32_Process') { return @([pscustomobject]@{ ProcessId = $PID; CommandLine = 'pwsh'; Name = 'pwsh.exe'; CreationDate = (Get-Date).AddMinutes(-5) }) }; @() }\n"
            + marker_ps()
            + own_record_ps(SEED_SESSION)
            + presentmon_functions(TEMPLATE) + "\n"
            "$sweep = Invoke-PresentMonOrphanSweep\n"
            "Write-Output ('SWEEP=' + ($sweep | ConvertTo-Json -Depth 10 -Compress))\n",
            encoding="utf-8",
        )
        proc = run_pwsh(["-File", str(script)])
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        sweep = json.loads(next(l[6:] for l in proc.stdout.splitlines() if l.startswith("SWEEP=")))
        self.assertFalse(sweep["ran"], out)
        self.assertEqual(sweep["skippedReason"], "own_phase_aborted_cleanup", out)
        self.assertEqual(sweep["actions"], [], out)
        self.assertEqual((d / "stopped.txt").read_text(encoding="utf-8").strip(), "", out)

    def test_k6_final_logman_stop_kill_unconfirmed_suppresses_outer_legacy_sweep(self) -> None:
        # Codex K6 final sibling: logman stop failing/timing out with unconfirmed Kill($true) suppresses outer legacy sweep
        d = self.stmp / "k6-final-logman-no-intel"
        root = d / "root"
        (root / "logs").mkdir(parents=True)
        (root / "running").mkdir(parents=True)
        (d / "cache").mkdir(parents=True)
        (d / "cache" / STUB_EXE).write_text("@echo off\r\nexit /b 0\r\n", encoding="ascii")
        stub = write_logman_stub(
            d,
            "$a = @($args)\n"
            "if ($a[0] -eq 'query') {\n"
            f"  $text = \"{LOGMAN_HEADER.replace(chr(10), '`n')}\"\n"
            f"  $text += \"{SEED_SESSION + ' '}Trace                         Running`n\"\n"
            f"  $text += \"{'PresentMon'.ljust(40)}Trace                         Running`n\"\n"
            "  Write-Output ($text + \"`nThe command completed successfully.\"); exit 0\n"
            "}\n",
        )
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            f"$Root = '{ps(root)}'\n"
            f"$Cache = '{ps(d / 'cache')}'\n"
            f"$PresentMonName = '{STUB_EXE}'\n"
            "$PresentMonSessionName = 'MLVAttr3-the-new-job'\n"
            "$presentMonOwnPhaseBudgetSeconds = 30\n"
            "$presentMonLogmanTimeoutSeconds = 5\n"
            f"$presentMonLogmanPath = '{ps(stub)}'\n"
            "function Write-JobTrace([string]$Message) { }\n"
            "function Stop-AttrCudaEtsSession { param([string]$SessionName, [string]$LogmanPath, [int]$TimeoutSeconds) "
            "[ordered]@{ exitCode = $null; timedOut = $true; confirmedExited = $false; error = 'logman did not exit within 5 s; Kill() failed: stub' } }\n"
            "function Get-Process { [CmdletBinding()] param([string[]]$Name, [int[]]$Id) "
            "if ($Name -contains 'PresentMonService') { return @() }; "
            "@([pscustomobject]@{ Id = $PID; Name = 'pwsh'; Path = $null; StartTime = (Get-Date).AddMinutes(-5) }) }\n"
            "function Get-CimInstance { [CmdletBinding()] param([string]$ClassName, [string]$Filter, [string[]]$Property) "
            "if ($ClassName -eq 'Win32_Process' -and $Filter -match 'ProcessId\\s*=\\s*(\\d+)') { return }; "
            "if ($ClassName -eq 'Win32_Process') { return @([pscustomobject]@{ ProcessId = $PID; CommandLine = 'pwsh'; Name = 'pwsh.exe'; CreationDate = (Get-Date).AddMinutes(-5) }) }; @() }\n"
            + marker_ps()
            + own_record_ps(SEED_SESSION)
            + presentmon_functions(TEMPLATE) + "\n"
            "$sweep = Invoke-PresentMonOrphanSweep\n"
            "Write-Output ('SWEEP=' + ($sweep | ConvertTo-Json -Depth 10 -Compress))\n",
            encoding="utf-8",
        )
        proc = run_pwsh(["-File", str(script)])
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        sweep = json.loads(next(l[6:] for l in proc.stdout.splitlines() if l.startswith("SWEEP=")))
        self.assertFalse(sweep["ran"], out)
        self.assertEqual(sweep["skippedReason"], "own_phase_aborted_cleanup", out)
        self.assertEqual(sweep["actions"], [], out)
        self.assertEqual(sweep["ownPhase"]["sessions"][0]["verdict"], "stop_failed", out)
        self.assertEqual(sweep["ownPhase"]["sessions"][0]["actions"][1]["error"], "logman_stop_timed_out_kill_unconfirmed", out)

    # --- mutations: each turns a green row red
    def test_mutation_without_the_liveness_check_a_live_owner_is_swept(self) -> None:
        mutated = mutate(TEMPLATE, "if (Test-PresentMonOrdinalText $rowCreated $createdText) {", "if ($false) {")
        _code, _sweep, d, out = self.bachelor("mut-liveness", own_record_ps(SEED_SESSION), hooks=owner_hook(kind="alive"), text=mutated)
        self.assertEqual(self.terminated_names(self.calls(d)), [SEED_SESSION], out)

    def test_mutation_liveness_by_order_keeps_a_reused_pid_alive(self) -> None:
        mutated = mutate(TEMPLATE, "if (Test-PresentMonOrdinalText $rowCreated $createdText) {", "if ($rowCreated -ge $createdText) {")
        _code, _sweep, d, out = self.bachelor("mut-order", own_record_ps(SEED_SESSION), hooks=owner_hook(kind="reused"), text=mutated)
        self.assertEqual(self.terminated_names(self.calls(d)), [], out)

    def test_mutation_without_the_marker_veto_the_marked_owner_is_swept(self) -> None:
        # both vetoes go: the verdict's, and the re-check's second marker read (r1 adversary pass 2 A4)
        mutated = mutate(mutate(TEMPLATE, "if (@($ChildPids) -contains $ownerPid) {", "if ($false) {"),
                         "if (@($markersAfter['childPids']) -contains [int]$again['ownerPid']) {", "if ($false) {")
        _code, _sweep, d, out = self.bachelor("mut-marker", own_record_ps(SEED_SESSION) + marker_ps("other-job", str(DEAD_PID)), text=mutated)
        self.assertEqual(self.terminated_names(self.calls(d)), [SEED_SESSION], out)

    def test_mutation_without_the_recheck_before_the_terminate_a_late_owner_is_terminated(self) -> None:
        mutated = mutate(TEMPLATE, "$beforeTerminate = Get-PresentMonOwnSessionRecheck -Name $name", "$beforeTerminate = [ordered]@{ verdict = 'eligible' }")
        _code, _sweep, d, out = self.bachelor("mut-recheck-terminate", own_record_ps(SEED_SESSION), hooks=owner_hook(alive_from=2), text=mutated)
        self.assertEqual(self.terminated_names(self.calls(d)), [SEED_SESSION], out)

    def test_mutation_without_the_recheck_before_the_stop_a_late_owner_is_stopped(self) -> None:
        mutated = mutate(TEMPLATE, "$beforeStop = Get-PresentMonOwnSessionRecheck -Name $name", "$beforeStop = [ordered]@{ verdict = 'eligible' }")
        _code, _sweep, d, out = self.bachelor("mut-recheck-stop", own_record_ps(SEED_SESSION), hooks=owner_hook(alive_from=3), helper_works=False, text=mutated)
        self.assertEqual(self.stopped(d), [SEED_SESSION], out)

    def test_mutation_admitting_the_default_session_makes_it_a_candidate(self) -> None:
        mutated = mutate(TEMPLATE, "if (-not ([string]$name).StartsWith('MLVAttr3-', 'OrdinalIgnoreCase')) { continue }", "if ($false) { continue }")
        _code, sweep, _d, out = self.foreign_run("mut-default", text=mutated)
        self.assertIn("PresentMon", self.verdicts(sweep), out)
        self.assertNotIn("PresentMon", self.own(sweep)["foreignBefore"])

    def test_mutation_without_the_post_check_a_lost_foreign_session_goes_unrecorded(self) -> None:
        mutated = mutate(TEMPLATE, "$phase['foreignLost'] = @($lost)", "$phase['foreignLost'] = @()")
        _code, sweep, _d, out = self.bachelor("mut-postcheck", own_record_ps(SEED_SESSION), terminate_also=(SEED_SESSION, "pm2_igs"), text=mutated)
        self.assertEqual(self.own(sweep)["foreignLost"], [], out)


# --------------------------------------------------------------------------------------------------------------------- kill_fallback
@requires_windows_pwsh
class KillFallbackTerminatesOwnSessionTests(SliceHarness, unittest.TestCase):
    """Item 2: after a job-issued Kill() the job's own named session is terminated, in Wait-PresentMonCapture and in Stop-PresentMonCapture."""

    def setUp(self) -> None:
        self.make_slice_dir()

    def run_stop(self, name: str, call: str, terminate_ends_process: bool, text: str | None = None) -> tuple[int, dict, list[str], str]:
        d = self.stmp / name
        d.mkdir(parents=True)
        calls = d / "calls.log"
        calls.write_text("", encoding="utf-8")
        body = text if text is not None else TEMPLATE
        ends = "Stop-Process -Id $global:capturePid -Force -ErrorAction SilentlyContinue; Start-Sleep -Milliseconds 300; " if terminate_ends_process else ""
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            "$Cache = 'C:\\no-such-cache'\n$PresentMonName = 'PresentMon-2.5.1-x64.exe'\n"
            + presentmon_functions(body) + "\n"
            f"$callsFile = '{ps(calls)}'\n"
            "function Invoke-PresentMonSessionTerminate([string]$SessionName, [int]$TimeoutSeconds = 10) {\n"
            "    Add-Content -LiteralPath $callsFile -Value \"terminate $SessionName\"\n"
            f"    {ends}[pscustomobject]@{{ exitCode = {'0' if terminate_ends_process else '1'}; timedOut = $false; error = $null }}\n"
            "}\n"
            "$p = Start-Process -FilePath 'ping.exe' -ArgumentList @('-n', '120', '127.0.0.1') -PassThru -WindowStyle Hidden\n"
            "$global:capturePid = $p.Id\n"
            "try {\n"
            f"    $r = {call}\n"
            "    Write-Output ('RESULT=' + ($r | ConvertTo-Json -Depth 6 -Compress))\n"
            "} finally { if (-not $p.HasExited) { $p.Kill() } }\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], timeout=180)
        result: dict = {}
        for line in proc.stdout.splitlines():
            if line.startswith("RESULT="):
                result = json.loads(line[len("RESULT="):])
        return proc.returncode, result, [l.strip() for l in calls.read_text(encoding="utf-8").splitlines() if l.strip()], proc.stdout + proc.stderr

    WAIT_CALL = "Wait-PresentMonCapture $p -SessionName 'MLVAttr3-the-job' -TimeoutSeconds 1 -KillWaitTimeoutSeconds 10"
    STOP_CALL = "Stop-PresentMonCapture $p -TimeoutSeconds 10 -SessionName 'MLVAttr3-the-job'"

    def test_wait_terminates_the_own_session_again_after_its_kill_fallback(self) -> None:
        code, result, calls, out = self.run_stop("wait-kill", self.WAIT_CALL, terminate_ends_process=False)
        self.assertEqual(code, 0, out)
        self.assertEqual(result["stopMethod"], "kill_fallback")
        self.assertEqual(calls, ["terminate MLVAttr3-the-job", "terminate MLVAttr3-the-job"], "one terminate before the Kill(), one after it")
        self.assertTrue(result["postKillTerminateIssued"])
        self.assertEqual(result["postKillTerminateExitCode"], 1)
        self.assertFalse(result["postKillTerminateTimedOut"])

    def test_wait_without_a_kill_issues_no_second_terminate(self) -> None:
        code, result, calls, out = self.run_stop("wait-clean", self.WAIT_CALL, terminate_ends_process=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(result["stopMethod"], "session_terminate")
        self.assertEqual(calls, ["terminate MLVAttr3-the-job"])
        self.assertFalse(result["postKillTerminateIssued"])
        self.assertIsNone(result["postKillTerminateExitCode"])

    def test_stop_terminates_the_own_session_again_after_its_kill(self) -> None:
        code, result, calls, out = self.run_stop("stop-kill", self.STOP_CALL, terminate_ends_process=False)
        self.assertEqual(code, 0, out)
        self.assertTrue(result["confirmedExited"])
        self.assertEqual(calls, ["terminate MLVAttr3-the-job", "terminate MLVAttr3-the-job"])
        self.assertEqual(result["postKillSessionTerminate"]["exitCode"], 1)

    def test_stop_without_a_kill_issues_no_second_terminate(self) -> None:
        code, result, calls, out = self.run_stop("stop-clean", self.STOP_CALL, terminate_ends_process=True)
        self.assertEqual(code, 0, out)
        self.assertEqual(calls, ["terminate MLVAttr3-the-job"])
        self.assertIsNone(result["postKillSessionTerminate"])

    def test_mutation_without_the_wait_post_kill_terminate_the_session_orphans_again(self) -> None:
        mutated = mutate(TEMPLATE, "$postKillTerminate = Invoke-PresentMonSessionTerminate -SessionName $SessionName -TimeoutSeconds 5", "$postKillTerminate = $null")
        _code, _result, calls, _out = self.run_stop("mut-wait", self.WAIT_CALL, terminate_ends_process=False, text=mutated)
        self.assertEqual(calls, ["terminate MLVAttr3-the-job"], "the inferred UM state: a killed capture's own session stays")

    def test_mutation_without_the_stop_post_kill_terminate_the_session_orphans_again(self) -> None:
        mutated = mutate(TEMPLATE, "$postKillSessionTerminate = Invoke-PresentMonSessionTerminate -SessionName $SessionName -TimeoutSeconds 5", "$postKillSessionTerminate = $null")
        _code, _result, calls, _out = self.run_stop("mut-stop", self.STOP_CALL, terminate_ends_process=False, text=mutated)
        self.assertEqual(calls, ["terminate MLVAttr3-the-job"])


# --------------------------------------------------------------------------------------------------------------------- the post-Kill terminate is published (r2, sol blocker 2)
KEEPALIVE_START = "$keepAliveHealthBeforeSmokeLaunch = Get-AttrCudaDisplayWakeKeepAliveHealth"
KEEPALIVE_END = "\n$smokeRc = $null"
SMOKE_FAILED_START = "if ($null -ne $smokeLaunchException -or $smokeRc -ne 0 -or -not (Test-Path -LiteralPath $resultPath)) {"
SMOKE_FAILED_END = "\n# CUDA-PERF-DISPLAY-IDENTITY-HARNESS-2 (sol BLOCKER 1 / fable HARDENING): the smoke run's own"
LOG_UNAVAILABLE_START = "try {\n    $runLog = Resolve-AttrCudaSmokeRunLog -ResultJsonPath $resultPath -ContainingRoot $Work\n} catch {"
LOG_UNAVAILABLE_END = "\n$logPath = $runLog.path"
POSTKILL_FIELD = "presentMonPostKillSessionTerminate"


@requires_windows_pwsh
class PostKillTerminateIsPublishedTests(SliceHarness, unittest.TestCase):
    """Item 2 of the evidence class: a failed post-Kill session terminate is visible on the job that caused it -- in the summary of every terminal that stops the capture through
    Stop-PresentMonCapture, and in the PRESENTMON_TIMEOUT reason -- not only through the NEXT job's sweep. The REAL Stop-PresentMonCapture runs (a real child process killed by it)
    with the terminate helper stubbed to fail (exit 1), as in sol's repro."""

    def setUp(self) -> None:
        self.make_slice_dir()

    def run_terminal(self, name: str, block: str, preamble: str, expect_exit: int, text: str | None = None) -> tuple[int, dict, str]:
        d = self.stmp / name
        pub = d / "pub"
        pub.mkdir(parents=True)
        body = text if text is not None else TEMPLATE
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            "$Cache = 'C:\\no-such-cache'\n$PresentMonName = 'PresentMon-2.5.1-x64.exe'\n"
            + presentmon_functions(body) + "\n"
            "function Invoke-PresentMonSessionTerminate([string]$SessionName, [int]$TimeoutSeconds = 10) { [pscustomobject]@{ exitCode = 1; timedOut = $false; error = 'stub: the session survived' } }\n"
            "function Save-Json($Object, [string]$Path) { [void](Publish-AttrCudaText -Path $Path -Value ($Object | ConvertTo-Json -Depth 30)) }\n"
            "function Write-JobTrace([string]$Message) { Add-Content -LiteralPath '" + ps(d / "trace.log") + "' -Value $Message }\n"
            f"$Pub = '{ps(pub)}'\n$FixtureRehearsal = $false\n$SourceCommit = ('1' * 40)\n$ClipId = '{OWNER_CLIP}'\n"
            "$PresentMonSessionName = 'MLVAttr3-the-job'\n$displayWake = [ordered]@{}\n$displayBlock = [ordered]@{ venue = 'ultra-magnus' }\n"
            "$presentMonProc = Start-Process -FilePath 'ping.exe' -ArgumentList @('-n', '120', '127.0.0.1') -PassThru -WindowStyle Hidden\n"
            + preamble + "\n"
            "try {\n" + block + "\n} finally { if (-not $presentMonProc.HasExited) { $presentMonProc.Kill() } }\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], timeout=180)
        summary_path = pub / "summary.json"
        summary = json.loads(summary_path.read_text(encoding="utf-8")) if summary_path.exists() else {}
        trace = (d / "trace.log").read_text(encoding="utf-8") if (d / "trace.log").exists() else ""
        self.assertEqual(proc.returncode, expect_exit, proc.stdout + proc.stderr)
        return proc.returncode, summary, trace

    def keepalive(self, name: str, text: str | None = None) -> tuple[int, dict, str]:
        body = text if text is not None else TEMPLATE
        return self.run_terminal(name, _slice(body, KEEPALIVE_START, KEEPALIVE_END),
                                 "function Get-AttrCudaDisplayWakeKeepAliveHealth($Handle) { [pscustomobject]@{ healthy = $false; reason = 'stub keep-alive failure' } }\n$displayWakeKeepAlive = $null", 26, text)

    def smoke_failed(self, name: str, text: str | None = None) -> tuple[int, dict, str]:
        body = text if text is not None else TEMPLATE
        return self.run_terminal(name, _slice(body, SMOKE_FAILED_START, SMOKE_FAILED_END),
                                 "$legOut = Join-Path $Pub 'legOut'; [void](New-Item -ItemType Directory -Path $legOut)\n$smokeRc = 1; $smokeLaunchException = $null; $resultPath = Join-Path $legOut 'result.json'\n"
                                 "$Work = $Pub; $smokeLaunchedAtUtc = [datetime]::UtcNow\n"
                                 "function Find-AttrCudaFailedSmokeDisplayLog($LegOut, $LaunchedAtUtc) { [pscustomobject]@{ found = $false; logPath = $null; reason = 'stub' } }", 18, text)

    def log_unavailable(self, name: str, text: str | None = None) -> tuple[int, dict, str]:
        body = text if text is not None else TEMPLATE
        return self.run_terminal(name, _slice(body, LOG_UNAVAILABLE_START, LOG_UNAVAILABLE_END),
                                 "function Resolve-AttrCudaSmokeRunLog($ResultJsonPath, $ContainingRoot) { throw 'stub: no run log' }\n$resultPath = Join-Path $Pub 'result.json'; $Work = $Pub; $smokeRc = 0", 16, text)

    def assert_published(self, summary: dict, trace: str) -> None:
        self.assertIn(POSTKILL_FIELD, summary, "the terminal drops the post-Kill terminate outcome")
        self.assertEqual(summary[POSTKILL_FIELD]["exitCode"], 1)
        self.assertEqual(summary[POSTKILL_FIELD]["error"], "stub: the session survived")
        self.assertTrue(summary["presentMonConfirmedExited"], "the Kill itself succeeded: only the session cleanup failed")
        self.assertIn("postKillTerminate", trace, "and the trace says so")

    def test_the_keepalive_terminal_publishes_a_failed_post_kill_terminate(self) -> None:
        _code, summary, trace = self.keepalive("keepalive")
        self.assertEqual(summary["result"], "KEEPALIVE_FAILED")
        self.assert_published(summary, trace)

    def test_the_smoke_run_failed_terminal_publishes_a_failed_post_kill_terminate(self) -> None:
        _code, summary, trace = self.smoke_failed("smoke-failed")
        self.assertEqual(summary["result"], "SMOKE_RUN_FAILED")
        self.assert_published(summary, trace)

    def test_the_smoke_log_unavailable_terminal_publishes_a_failed_post_kill_terminate(self) -> None:
        _code, summary, trace = self.log_unavailable("log-unavailable")
        self.assertEqual(summary["result"], "SMOKE_LOG_UNAVAILABLE")
        self.assert_published(summary, trace)

    def test_a_terminal_whose_capture_needed_no_kill_publishes_no_post_kill_outcome(self) -> None:
        # the capture exits when its session is terminated (the stop never reaches the Kill): nothing is claimed
        d = self.stmp / "no-kill"
        text = TEMPLATE
        _code, summary, _trace = self.run_terminal("no-kill", _slice(text, KEEPALIVE_START, KEEPALIVE_END),
                                                   "function Get-AttrCudaDisplayWakeKeepAliveHealth($Handle) { [pscustomobject]@{ healthy = $false; reason = 'stub keep-alive failure' } }\n$displayWakeKeepAlive = $null\n"
                                                   "$presentMonProc.Kill(); [void]$presentMonProc.WaitForExit(5000)", 26)
        self.assertIsNone(summary.get(POSTKILL_FIELD))
        self.assertTrue(d.exists())

    def test_mutation_without_the_keepalive_field_the_failed_cleanup_is_unpublished_again(self) -> None:
        mutated = mutate(TEMPLATE, "presentMonPostKillSessionTerminate=$presentMonStopOnKeepAliveFailure.postKillSessionTerminate", "presentMonConfirmedExitedAgain=$presentMonStopOnKeepAliveFailure.confirmedExited")
        _code, summary, _trace = self.keepalive("mut-keepalive", text=mutated)
        self.assertNotIn(POSTKILL_FIELD, summary)

    def test_mutation_without_the_smoke_run_failed_field_the_failed_cleanup_is_unpublished_again(self) -> None:
        mutated = mutate(TEMPLATE, "presentMonPostKillSessionTerminate=$presentMonStop.postKillSessionTerminate\n        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<\n        # DVE-LEG-TERMINALS-1 >>>\n        smokeEvidence=",
                         "presentMonConfirmedExitedAgain=$presentMonStop.confirmedExited\n        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<\n        # DVE-LEG-TERMINALS-1 >>>\n        smokeEvidence=")
        _code, summary, _trace = self.smoke_failed("mut-smoke-failed", text=mutated)
        self.assertNotIn(POSTKILL_FIELD, summary)

    def test_mutation_without_the_log_unavailable_field_the_failed_cleanup_is_unpublished_again(self) -> None:
        mutated = mutate(TEMPLATE, "presentMonPostKillSessionTerminate=$presentMonStop.postKillSessionTerminate\n        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<\n        sourceCommit=",
                         "presentMonConfirmedExitedAgain=$presentMonStop.confirmedExited\n        # UM-PRESENTMON-ORPHAN-SWEEP-1 <<<\n        sourceCommit=")
        _code, summary, _trace = self.log_unavailable("mut-log-unavailable", text=mutated)
        self.assertNotIn(POSTKILL_FIELD, summary)

    def test_mutation_without_the_timeout_detail_the_reason_drops_the_cleanup_again(self) -> None:
        mutated = mutate(TEMPLATE, "$waitErrorText = $waitErrorText + ' postKillTerminate=' + (Format-PresentMonSessionTerminateText $postKillTerminate)", "$null = $postKillTerminate")
        _code, _summary, out = self.wait_timeout("mut-timeout-reason", text=mutated)
        self.assertIn("PRESENTMON_TIMEOUT", out)
        self.assertNotIn("postKillTerminate", out)

    def test_the_timeout_reason_says_when_no_post_kill_terminate_was_issued(self) -> None:
        # the legacy passive wait (no session name) never terminates a session: the reason does not pretend it did
        d = self.stmp / "legacy-timeout"
        d.mkdir(parents=True)
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            "$Cache = 'C:\\no-such-cache'\n$PresentMonName = 'PresentMon-2.5.1-x64.exe'\n"
            + presentmon_functions() + "\n"
            "$p = [pscustomobject]@{ HasExited = $false; ExitCode = $null }\n"
            "Add-Member -InputObject $p -MemberType ScriptMethod -Name WaitForExit -Value { param($ms) $false }\n"
            "Add-Member -InputObject $p -MemberType ScriptMethod -Name Kill -Value { }\n"
            "try { [void](Wait-PresentMonCapture $p -TimeoutSeconds 1 -KillWaitTimeoutSeconds 1); Write-Output 'NO_THROW' } catch { Write-Output ('ERR=' + $_.Exception.Message) }\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], timeout=120)
        self.assertIn("postKillTerminate=<not issued>", proc.stdout, proc.stdout + proc.stderr)

    def test_a_timeout_reason_carries_the_post_kill_terminate_outcome(self) -> None:
        # Wait-PresentMonCapture throws PRESENTMON_TIMEOUT when the capture survives the Kill; the reason is all a reader gets of that stop, so it names the post-Kill terminate
        _code, _summary, out = self.wait_timeout("timeout-reason")
        self.assertIn("PRESENTMON_TIMEOUT", out)
        self.assertRegex(out, r"postKillTerminate=exitCode:1 timedOut:False error:stub: the session survived")

    def wait_timeout(self, name: str, text: str | None = None) -> tuple[int, dict, str]:
        d = self.stmp / name
        d.mkdir(parents=True)
        body = text if text is not None else TEMPLATE
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            "$Cache = 'C:\\no-such-cache'\n$PresentMonName = 'PresentMon-2.5.1-x64.exe'\n"
            + presentmon_functions(body) + "\n"
            "function Invoke-PresentMonSessionTerminate([string]$SessionName, [int]$TimeoutSeconds = 10) { [pscustomobject]@{ exitCode = 1; timedOut = $false; error = 'stub: the session survived' } }\n"
            # a capture that survives both the terminate and the Kill()
            "$p = [pscustomobject]@{ HasExited = $false; ExitCode = $null }\n"
            "Add-Member -InputObject $p -MemberType ScriptMethod -Name WaitForExit -Value { param($ms) $false }\n"
            "Add-Member -InputObject $p -MemberType ScriptMethod -Name Kill -Value { }\n"
            "try { [void](Wait-PresentMonCapture $p -SessionName 'MLVAttr3-the-job' -TimeoutSeconds 1 -KillWaitTimeoutSeconds 1); Write-Output 'NO_THROW' } catch { Write-Output ('ERR=' + $_.Exception.Message) }\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)], timeout=120)
        return proc.returncode, {}, proc.stdout + proc.stderr


# --------------------------------------------------------------------------------------------------------------------- typed evidence in the job
@requires_windows_pwsh
class EventsLostEvidenceInTheJobTests(_StopHarness, unittest.TestCase):
    """Item 3, in the job: PresentMon's stderr saying events were lost is a typed detail in presentmon-capture.json and in the failure terminals' PresentMon reason."""

    def setUp(self) -> None:
        self.make_slice_dir()

    def run_parse_with_events(self, name: str, events_lost_stderr: bytes | None = None, text: str | None = None) -> tuple[int, dict, Path, str]:
        """The real display-report failure branch against the UM-2 shape, after the evidence step: $presentMonEventsLost is what the job's own scan produces from the stderr."""
        d = self.stmp / name
        pub = d / "pub"
        pub.mkdir(parents=True)
        cs = d / "contact-sheet"
        cs.mkdir()
        for fname, data in SIX_FRAMES.items():
            (cs / fname).write_bytes(data)
        (d / "run.log").write_text(um_run_log(UM2_GPU_SUMMARY), encoding="utf-8")
        stderr = d / "presentmon-stderr.txt"
        if events_lost_stderr is not None:
            stderr.write_bytes(events_lost_stderr)
        body = text if text is not None else TEMPLATE
        script = d / "probe.ps1"
        script.write_text(
            "$ErrorActionPreference = 'Stop'\n"
            f"Import-Module '{ps(MODULE)}' -Force\n"
            + gpu_summary_fn(body) + "\n"
            f"$Pub = '{ps(pub)}'\n$FixtureRehearsal = $false\n$SourceCommit = ('1' * 40)\n$ClipId = '{OWNER_CLIP}'\n"
            "function Save-Json($Object, [string]$Path) { [void](Publish-AttrCudaText -Path $Path -Value ($Object | ConvertTo-Json -Depth 30)) }\n"
            "function Write-JobTrace([string]$Message) { }\nfunction Get-AttrCudaDisplayResultTail([object]$DisplayBlock) { '' }\n"
            f"$rawLog = [IO.File]::ReadAllText('{ps(d / 'run.log')}')\n$measuredSmokeSessionId = '1'\n"
            "$gpuSummary = Get-LastGpuSummary $rawLog $measuredSmokeSessionId\n"
            "$gpuFramesTotal = $gpuSummary.gpuReconReadbackFrames + $gpuSummary.gpuTextureReadbackFrames + $gpuSummary.gpuTextureNoReadbackFrames\n"
            f"$presentMonEventsLost = Get-AttrCudaPresentMonEventsLost -StderrPath '{ps(stderr)}'\n"
            f"$displayReport = [pscustomobject]@{{ status = 'PRESENTMON_UNAVAILABLE'; reason = '{UM2_REASON.replace(chr(39), chr(39) * 2)}'; chains = @(); clockBracket = $null }}\n"
            "$displayAsleepOverridden = $false\n$presentMonCaptureStartUtc = [datetime]::UtcNow\n$displayWake = [ordered]@{}\n$displayBlock = [ordered]@{ venue = 'ultra-magnus' }\n"
            "$diagnostics = [ordered]@{}\n$rows = @(1..3)\n$stats = [ordered]@{}\n"
            f"$ContactSheetEnabled = $true\n$contactSheetDir = '{ps(cs)}'\n"
            + _slice(body, PARSE_START, PARSE_END) + "\nWrite-Output 'RESULT=NO_FAILURE_BRANCH_TAKEN'\n", encoding="utf-8")
        proc = run_pwsh(["-File", str(script)])
        summary_path = pub / "summary.json"
        summary = json.loads(summary_path.read_text(encoding="utf-8")) if summary_path.exists() else {}
        return proc.returncode, summary, pub, proc.stdout + proc.stderr

    def test_a_wait_failure_carries_the_typed_detail_in_the_capture_json_and_the_reason(self) -> None:
        code, summary, pub, out = self.run_stop("lost-wait", "throw", csv=None, streams=(b"", LOST_LINE.encode("ascii")))
        self.assertEqual(code, 23, out)
        capture = json.loads((pub / "presentmon-capture.json").read_text(encoding="utf-8"))
        self.assertTrue(capture["eventsLost"]["detected"])
        self.assertEqual(capture["eventsLost"]["maxReported"], 15318)
        self.assertIn("PRESENTMON_EVENTS_LOST", summary["reason"])
        self.assertIn("PRESENTMON_TIMEOUT", summary["reason"], "the original reason is kept, the detail is added")
        self.assertIn("PRESENTMON_EVENTS_LOST", out, "and so is the RESULT line")

    def test_a_clean_wait_failure_carries_no_detail(self) -> None:
        code, summary, pub, out = self.run_stop("clean-wait", "throw", csv=None, streams=(b"", b"Started recording.\n"))
        self.assertEqual(code, 23, out)
        self.assertFalse(json.loads((pub / "presentmon-capture.json").read_text(encoding="utf-8"))["eventsLost"]["detected"])
        self.assertNotIn("PRESENTMON_EVENTS_LOST", summary["reason"])

    def test_the_display_report_failure_reads_as_the_cause_not_as_output_does_not_exist(self) -> None:
        code, summary, _pub, out = self.run_parse_with_events("lost-parse", events_lost_stderr=LOST_LINE.encode("ascii"))
        self.assertEqual(code, 23, out)
        self.assertTrue(summary["reason"].startswith(UM2_REASON), summary["reason"])
        self.assertIn("PRESENTMON_EVENTS_LOST", summary["reason"])
        self.assertIn("PRESENTMON_EVENTS_LOST", out)

    def test_a_display_report_failure_without_a_loss_keeps_its_reason_verbatim(self) -> None:
        code, summary, _pub, out = self.run_parse_with_events("clean-parse")
        self.assertEqual(code, 23, out)
        self.assertEqual(summary["reason"], UM2_REASON)

    SWEEP_CALL = "$displayReport = Add-AttrCudaPresentMonOrphanSweepDetailToReport -Report $displayReport -Sweep $presentMonOrphanSweep"
    SKIPPED_SWEEP = "$presentMonOrphanSweep = [ordered]@{ ran = $false; skippedReason = 'presentmon_process_alive'; livePresentMonProcessIds = @(43684) }\n"

    def test_a_display_report_failure_after_a_skipped_sweep_names_the_sweep(self) -> None:
        # BACHELOR-CUDA-PRESENTMON-CSV-MISSING-1: the 16 Bachelor cuda legs of 2026-10-27 read only "PresentMon output does not exist" while the sweep had been skipped on every one
        injected = mutate(TEMPLATE, self.SWEEP_CALL, self.SKIPPED_SWEEP + self.SWEEP_CALL)
        code, summary, _pub, out = self.run_parse_with_events("skipped-sweep-parse", text=injected)
        self.assertEqual(code, 23, out)
        self.assertTrue(summary["reason"].startswith(UM2_REASON), summary["reason"])
        self.assertIn("[PRESENTMON_ORPHAN_SWEEP_INCOMPLETE: skipped=presentmon_process_alive livePids=43684]", summary["reason"])
        self.assertIn("PRESENTMON_ORPHAN_SWEEP_INCOMPLETE", out, "and so is the RESULT line")

    def test_mutation_without_the_sweep_detail_the_reason_is_bare_again(self) -> None:
        injected = mutate(TEMPLATE, self.SWEEP_CALL, self.SKIPPED_SWEEP + "$null = $presentMonOrphanSweep")
        _code, summary, _pub, _out = self.run_parse_with_events("mut-sweep-detail", text=injected)
        self.assertEqual(summary["reason"], UM2_REASON)

    def test_both_capture_json_statements_carry_the_orphan_sweep_and_the_events_lost_record(self) -> None:
        self.assertEqual(TEMPLATE.count("orphanSweep=$presentMonOrphanSweep"), 2)
        self.assertEqual(TEMPLATE.count("eventsLost=$presentMonEventsLost"), 2)

    def test_the_events_lost_scan_runs_after_the_stop_and_before_the_terminals(self) -> None:
        block = wait_block()
        self.assertLess(block.index("Publish-AttrCudaPresentMonCaptureEvidence"), block.index("$presentMonEventsLost = Get-AttrCudaPresentMonEventsLost"))
        self.assertLess(block.index("$presentMonEventsLost = Get-AttrCudaPresentMonEventsLost"), block.rindex("exit 23"))

    def test_mutation_without_the_wait_failure_detail_the_reason_is_bare_again(self) -> None:
        mutated = mutate(TEMPLATE, "$presentMonWaitError = Add-AttrCudaPresentMonEventsLostDetail -Reason $presentMonWaitError -EventsLost $presentMonEventsLost", "$null = $presentMonEventsLost")
        _code, summary, _pub, _out = self.run_stop("mut-wait-detail", "throw", csv=None, streams=(b"", LOST_LINE.encode("ascii")), text=mutated)
        self.assertNotIn("PRESENTMON_EVENTS_LOST", summary["reason"])

    def test_mutation_without_the_display_report_detail_the_reason_is_bare_again(self) -> None:
        mutated = mutate(TEMPLATE, "$displayReport = Add-AttrCudaPresentMonEventsLostDetailToReport -Report $displayReport -EventsLost $presentMonEventsLost", "$null = $presentMonEventsLost")
        _code, summary, _pub, _out = self.run_parse_with_events("mut-parse-detail", events_lost_stderr=LOST_LINE.encode("ascii"), text=mutated)
        self.assertNotIn("PRESENTMON_EVENTS_LOST", summary["reason"])

    def test_mutation_without_the_scan_the_capture_json_has_no_record(self) -> None:
        mutated = mutate(TEMPLATE, "$presentMonEventsLost = Get-AttrCudaPresentMonEventsLost -StderrPath $presentMonStderrPath", "$presentMonEventsLost = $null")
        _code, _summary, pub, _out = self.run_stop("mut-scan", "throw", csv=None, streams=(b"", LOST_LINE.encode("ascii")), text=mutated)
        self.assertIsNone(json.loads((pub / "presentmon-capture.json").read_text(encoding="utf-8"))["eventsLost"])


# --------------------------------------------------------------------------------------------------------------------- static pins
class StaticTests(unittest.TestCase):
    def test_every_new_module_function_is_exported_and_spliced_into_the_job_inside_its_bracket(self) -> None:
        generator = lf(GENERATOR.read_text(encoding="utf-8"))
        module = MODULE.read_text(encoding="utf-8")
        for name in NEW_MODULE_FUNCTIONS:
            self.assertIn(f"function {name} {{", module)
            self.assertIn(f"'{name}'", generator, "named in the generator's embed list")
        export = module[module.index("Export-ModuleMember -Function"):]
        for name in NEW_MODULE_FUNCTIONS:
            self.assertIn(name, export)

    def test_the_template_text_added_by_the_card_is_bracketed(self) -> None:
        opens = TEMPLATE.count(OPEN)
        closes = TEMPLATE.count(CLOSE)
        self.assertEqual(opens, closes)
        self.assertGreater(opens, 0)

    def test_the_sweep_function_never_uses_add_type_or_a_static_the_write_scan_does_not_list(self) -> None:
        sweep = _slice(TEMPLATE, "function Get-PresentMonLiveProcessId(", "\nfunction Split-PresentMonCsvLine(")
        self.assertNotIn("Add-Type", sweep)
        self.assertNotIn("::", sweep)

    def test_the_spawn_failure_summary_carries_the_sweep_record(self) -> None:
        block = _slice(TEMPLATE, "if ($null -ne $presentMonSpawnError) {", "$presentMonPostSpawnUtc = (Get-Date).ToUniversalTime()")
        self.assertIn("presentMonOrphanSweep=$presentMonOrphanSweep", block)


if __name__ == "__main__":
    unittest.main()
