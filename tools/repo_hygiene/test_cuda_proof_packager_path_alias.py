"""CUDA-PROOF-PACKAGER-PATH-ALIAS-1: tools/profiling/package-local-cuda-proof-result.ps1 must
refuse to run when two of its destinations (summary input, markdown report, JSON report, packet
manifest, packet) are the SAME physical file under different spellings.

A2 (#871 adversary ef31edb1): a second spelling of the report directory (SUBST, mapped drive,
8.3 short name, or a junction where SUBST is unavailable) that resolves to the same physical
directory must not let the packet step erase the published JSON report.

A3 (#871 adversary ef31edb1): whether two names that differ only in case collide is a property of
the OUTPUT directory itself, never of the summary directory, and an unknown answer fails closed.
This host cannot create a case-sensitive directory without the WSL feature, so the A3 rows drive
the seam (Get-DirectoryCaseSensitivity) that answers that question, lifted out of the packager
with the PowerShell parser; the end-to-end rows use real junctions, real 8.3 names and real case
twins on ordinary NTFS.
"""

from __future__ import annotations

import ctypes
import datetime
import json
import os
import re
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PACKAGER = ROOT / "tools" / "profiling" / "package-local-cuda-proof-result.ps1"
PWSH = shutil.which("pwsh")

SUMMARY = {
    "schema": "mlvapp-local-cuda-playback-dng-smoke.v1",
    "status": "planned",
    "dryRun": True,
    "host": {"name": "H"},
    "inputs": {},
    "failures": [],
    "warnings": [],
    "proof": {},
}

SEAM_FUNCTIONS = (
    "Initialize-PathIdentityType",
    "Get-DirectoryCaseSensitivity",
    "Get-OutputPathKeys",
    "Assert-DistinctProofPaths",
)


def _ps_quote(value: str) -> str:
    return "'" + value.replace("'", "''") + "'"


def _short_path(path: Path) -> str:
    buf = ctypes.create_unicode_buffer(1024)
    n = ctypes.windll.kernel32.GetShortPathNameW(str(path), buf, len(buf))
    return buf.value if n else str(path)


@unittest.skipIf(PWSH is None, "pwsh is not on PATH")
@unittest.skipUnless(os.name == "nt", "the packager is a Windows host tool")
class CudaProofPackagerPathAliasTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="cudaproofalias-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name).resolve()

    def make_run(self, name: str) -> Path:
        run = self.tmp / name
        run.mkdir()
        (run / "summary.json").write_text(json.dumps(SUMMARY), encoding="utf-8")
        return run

    def make_junction(self, link: Path, target: Path) -> None:
        made = subprocess.run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
             f"New-Item -ItemType Junction -Path {_ps_quote(str(link))} -Target {_ps_quote(str(target))} | Out-Null"],
            capture_output=True, text=True,
        )
        if made.returncode != 0 or not link.exists():
            self.skipTest(f"cannot create a junction here: {made.stderr}")
        # os.rmdir drops the junction itself and never walks into its target.
        self.addCleanup(lambda: os.path.isdir(link) and os.rmdir(link))

    def package(self, *args: str, repo: Path = ROOT) -> subprocess.CompletedProcess:
        return subprocess.run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(PACKAGER),
             "-RepoRoot", str(repo), *args],
            capture_output=True, text=True, timeout=600,
        )

    def make_stub_repo(self, race: str) -> Path:
        """A repo whose proof summarizer plays ANOTHER process: it runs `race` (PowerShell) after
        the packager's identity check has passed, then writes a minimal report to -Output."""
        repo = self.tmp / "stub-repo"
        (repo / "tools" / "profiling").mkdir(parents=True)
        (repo / "tools" / "profiling" / "summarize-local-cuda-proof.ps1").write_text(
            "param([string]$RepoRoot, [string]$SummaryPath, [string]$Output, [switch]$Json)\n"
            "$ErrorActionPreference = 'Stop'\n"
            + race + "\n"
            "if ($Json) { '{\"status\":\"NOT_QUOTABLE\",\"blockers\":[],\"warnings\":[]}' | Set-Content -LiteralPath $Output -Encoding UTF8 }\n"
            "else { '# stub report' | Set-Content -LiteralPath $Output -Encoding UTF8 }\n"
            "exit 0\n",
            encoding="utf-8",
        )
        return repo

    def assert_summary_intact(self, summary: Path, proc: subprocess.CompletedProcess) -> None:
        out = proc.stdout + proc.stderr
        self.assertTrue(summary.exists(), "the summary input was deleted\n" + out)
        self.assertEqual(json.loads(summary.read_text(encoding="utf-8-sig")), SUMMARY, out)

    def assert_refused_and_report_intact(self, proc: subprocess.CompletedProcess, report_json: Path) -> None:
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        if report_json.exists():
            data = report_json.read_bytes()
            self.assertFalse(data.startswith(b"PK"), "the packet zip was written over the JSON report")
            json.loads(data.decode("utf-8-sig"))

    # ---- A2: a second spelling of the same physical directory ------------------------------------

    def test_a2_junction_spelling_of_the_run_dir_as_packet_path_is_refused(self) -> None:
        run = self.make_run("proof-run")
        alias = self.tmp / "proof-alias"
        self.make_junction(alias, run)
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(alias / "proof-report.json"))
        self.assert_refused_and_report_intact(proc, run / "proof-report.json")

    def test_a2_short_name_spelling_of_the_run_dir_as_packet_path_is_refused(self) -> None:
        run = self.make_run("proof-run-with-a-long-directory-name")
        short = _short_path(run)
        if short.lower() == str(run).lower():
            self.skipTest("8.3 short names are disabled on this volume")
        proc = self.package("-RunRoot", str(run), "-PacketPath", os.path.join(short, "proof-report.json"))
        self.assert_refused_and_report_intact(proc, run / "proof-report.json")

    def test_a2_junction_spelling_of_the_report_dir_as_report_path_is_refused(self) -> None:
        run = self.make_run("proof-run")
        out = self.tmp / "out"
        out.mkdir()
        alias = self.tmp / "out-alias"
        self.make_junction(alias, out)
        proc = self.package("-RunRoot", str(run), "-ReportPath", str(out / "report.md"),
                            "-PacketPath", str(alias / "report.json"))
        self.assert_refused_and_report_intact(proc, out / "report.json")

    # ---- A3: case twins are judged by the output directory ---------------------------------------

    def test_a3_case_twin_of_the_json_report_in_a_case_insensitive_output_dir_is_refused(self) -> None:
        run = self.make_run("case-run")
        out = self.tmp / "out"
        out.mkdir()
        proc = self.package("-RunRoot", str(run), "-ReportPath", str(out / "report.md"),
                            "-PacketPath", str(out / "REPORT.JSON"))
        self.assert_refused_and_report_intact(proc, out / "report.json")

    # ---- r1 adversary 8b385e21 A1: Compress-Archive names an extensionless packet X.zip ---------

    def test_r1_a1_extensionless_packet_path_is_judged_as_the_zip_it_becomes(self) -> None:
        run = self.tmp / "run"
        run.mkdir()
        source = self.tmp / "source.zip"
        source.write_text(json.dumps(SUMMARY), encoding="utf-8")
        proc = self.package("-RunRoot", str(run), "-SummaryPath", str(source),
                            "-PacketPath", str(self.tmp / "source"))
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        self.assertEqual(json.loads(source.read_text(encoding="utf-8-sig"))["schema"], SUMMARY["schema"])

    def test_r1_a1_every_compress_archive_site_names_the_zip_it_really_writes(self) -> None:
        for rel, var in (
            ("tools/profiling/package-local-cuda-proof-result.ps1", "$packetFullPath"),
            ("tools/profiling/run-ultramagnus-p3-validation.ps1", "$packetFullPath"),
            ("tools/profiling/invoke-ultramagnus-cdng-export-evidence.ps1", "$RemotePacketPath"),
        ):
            text = (ROOT / rel).read_text(encoding="utf-8")
            with self.subTest(rel=rel):
                self.assertIn(f"if (-not [System.IO.Path]::GetExtension({var})) {{", text)
                self.assertIn(f"{var} += \".zip\"", text)

    # ---- r1 adversary 795471dd A1 (+ advisory A2): Compress-Archive has no literal path form -----

    def test_r1b_a1_wildcard_packet_parent_is_refused_before_it_selects_another_dir(self) -> None:
        run = self.make_run("run")
        (self.tmp / "a").mkdir()
        (self.tmp / "[a]").mkdir()
        proc = self.package("-RunRoot", str(run), "-ReportPath", str(self.tmp / "a" / "report.md"),
                            "-PacketPath", str(self.tmp / "[a]" / "report.json"))
        self.assert_refused_and_report_intact(proc, self.tmp / "a" / "report.json")

    def test_r1b_a2_wildcard_run_root_is_refused_before_it_packages_another_dir(self) -> None:
        run = self.make_run("[a]")
        (self.tmp / "a").mkdir()
        (self.tmp / "a" / "decoy.txt").write_text("WRONG RUN", encoding="utf-8")
        packet = self.tmp / "packet.zip"
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(packet))
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        self.assertFalse(packet.exists())

    def test_r1b_a1_every_compress_archive_destination_refuses_wildcards(self) -> None:
        for rel, var in (
            ("tools/profiling/package-local-cuda-proof-result.ps1", "$archivePath"),
            ("tools/profiling/run-ultramagnus-p3-validation.ps1", "$archivePath"),
            ("tools/profiling/invoke-ultramagnus-cdng-export-evidence.ps1", "$RemotePacketPath"),
            ("tools/profiling/export-release-cuda-dogfood-kit.ps1", "$archivePath"),
            ("tools/profiling/bachelor/playback-attr-3-cuda-assemble.ps1", "$archivePath"),
        ):
            text = (ROOT / rel).read_text(encoding="utf-8")
            with self.subTest(rel=rel):
                # r2 (adversary 29340af9 A3): the -Path side (the directory archived) is checked
                # with the destination wherever this card owns the site.
                sources = {
                    "run-ultramagnus-p3-validation.ps1": "@($packetFullPath, $runRootResolved)",
                    "package-local-cuda-proof-result.ps1": "@($packetFullPath, $runRootResolved)",
                    "export-release-cuda-dogfood-kit.ps1": "@($zipPath, $kitRoot)",
                    "playback-attr-3-cuda-assemble.ps1": "@($stagedPkgPath, $releaseDir)",
                }
                if Path(rel).name in sources:
                    self.assertIn(f"foreach ($archivePath in {sources[Path(rel).name]})", text)
                self.assertIn(f"[System.Management.Automation.WildcardPattern]::ContainsWildcardCharacters({var})", text)
                # r2 (key3 opus B2): the predicate skips the character after a backtick, while
                # Compress-Archive -Path unescapes it, so the backtick itself is refused too.
                self.assertIn(f"ContainsWildcardCharacters({var}) -or {var}.Contains('`')", text)

    # ---- r2 key3 opus B2: a backtick-escaped bracket in the run root -------------------------------

    def test_r2_backtick_escaped_wildcard_run_root_is_refused(self) -> None:
        run = self.make_run("run`[a")
        (self.tmp / "run[a").mkdir()
        (self.tmp / "run[a" / "decoy.txt").write_text("WRONG RUN", encoding="utf-8")
        packet = self.tmp / "packet.zip"
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(packet))
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        self.assertFalse(packet.exists())

    # ---- r2 keys fable B1 / opus B1: an 8.3 name of an output that does not exist yet ---------

    def test_r2_short_name_of_a_not_yet_written_output_as_packet_path_is_refused(self) -> None:
        probe = self.tmp / "probe-long-file-name.json"
        probe.write_text("{}", encoding="utf-8")
        if _short_path(probe).lower() == str(probe).lower():
            self.skipTest("8.3 short names are disabled on this volume")
        for created_later, short in (("proof-report.json", "PROOF-~1.JSO"),
                                     ("local-cuda-proof-packet-manifest.json", "LOCAL-~1.JSO")):
            with self.subTest(created_later=created_later):
                run = self.make_run(f"fresh-{short[:5]}")
                proc = self.package("-RunRoot", str(run), "-PacketPath", str(run / short))
                out = proc.stdout + proc.stderr
                self.assertNotEqual(proc.returncode, 0, out)
                self.assertIn("Refusing to package", out)
                target = run / created_later
                self.assertTrue(target.exists(), f"{created_later} was deleted by the packet step\n{out}")
                self.assertFalse(target.read_bytes().startswith(b"PK"), out)
                json.loads(target.read_text(encoding="utf-8-sig"))

    # ---- r2 adversary 29340af9 A1 / sol B1: an NTFS stream spelling of an output --------------

    def test_r2_stream_spelling_of_the_json_report_as_report_path_is_refused(self) -> None:
        for leaf in ("report.json::$DATA", "report.json:$DATA", "report.md:alt"):
            with self.subTest(leaf=leaf):
                run = self.make_run(f"stream-run-{len(leaf)}-{leaf[-3:].strip(':$')}")
                out_dir = self.tmp / f"out-{run.name}"
                out_dir.mkdir()
                proc = self.package("-RunRoot", str(run), "-ReportPath", str(out_dir) + "\\" + leaf,
                                    "-PacketPath", str(self.tmp / f"{run.name}.zip"))
                out = proc.stdout + proc.stderr
                self.assertNotEqual(proc.returncode, 0, out)
                self.assertIn("Refusing to package", out)
                self.assertEqual(list(out_dir.iterdir()), [], out)

    # ---- r2 adversary 29340af9 A2 / sol B2: an alias created AFTER the identity check ----------

    def test_r2_hard_link_to_the_summary_created_after_the_check_cannot_overwrite_it(self) -> None:
        run = self.make_run("race-run")
        out_dir = self.tmp / "out"
        out_dir.mkdir()
        repo = self.make_stub_repo(
            "if (-not $Json) { New-Item -ItemType HardLink -Path $Output -Target $SummaryPath | Out-Null }")
        proc = self.package("-RunRoot", str(run), "-ReportPath", str(out_dir / "report.md"),
                            "-PacketPath", str(self.tmp / "packet.zip"), repo=repo)
        self.assert_summary_intact(run / "summary.json", proc)
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertFalse((self.tmp / "packet.zip").exists())

    def test_r2_packet_dir_junction_retargeted_after_the_check_cannot_delete_the_summary(self) -> None:
        run = self.make_run("race-run")
        elsewhere = self.tmp / "elsewhere"
        elsewhere.mkdir()
        pdir = self.tmp / "pdir"
        self.make_junction(pdir, elsewhere)
        repo = self.make_stub_repo(
            "if ($Json) { [System.IO.Directory]::Delete(" + _ps_quote(str(pdir)) + ", $false);"
            " New-Item -ItemType Junction -Path " + _ps_quote(str(pdir)) + " -Target " + _ps_quote(str(run))
            + " | Out-Null }")
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(pdir / "summary.json"), repo=repo)
        self.assert_summary_intact(run / "summary.json", proc)
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)

    # ---- r2 adversary ba6c72f4 A1: a destination used as another one's parent directory --------

    def test_r2_packet_under_the_markdown_report_path_is_refused_not_packaged_without_it(self) -> None:
        run = self.make_run("nested-run")
        out_dir = self.tmp / "out"
        out_dir.mkdir()
        proc = self.package("-RunRoot", str(run), "-ReportPath", str(out_dir / "report.md"),
                            "-PacketPath", str(out_dir / "report.md" / "packet.zip"))
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        self.assertFalse((out_dir / "report.md" / "packet.zip").exists(), out)

    # ---- r2 adversary ba6c72f4 A2: the dry run plans a packet that IS the manifest ------------

    def test_r2_dry_run_short_name_of_the_manifest_as_packet_path_is_refused(self) -> None:
        probe = self.tmp / "probe-long-file-name.json"
        probe.write_text("{}", encoding="utf-8")
        if _short_path(probe).lower() == str(probe).lower():
            self.skipTest("8.3 short names are disabled on this volume")
        run = self.make_run("dry-run")
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(run / "LOCAL-~1.JSO"), "-DryRun")
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)

    # ---- r2 adversary ba6c72f4 A3 (advisory): a failed run releases what it holds -------------

    def test_r2_a_failed_dot_sourced_run_releases_its_holds(self) -> None:
        run = self.make_run("dot-run")
        summary = run / "summary.json"
        script = (
            "$ErrorActionPreference = 'Stop'\n"
            f"try {{ . {_ps_quote(str(PACKAGER))} -RepoRoot {_ps_quote(str(ROOT))} -RunRoot {_ps_quote(str(run))}"
            f" -PacketPath {_ps_quote(str(summary))} }} catch {{ Write-Output 'PACKAGER_FAILED' }}\n"
            f"[System.IO.File]::WriteAllText({_ps_quote(str(summary))}, 'released')\n"
            "Write-Output 'WROTE'\n"
        )
        proc = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                              capture_output=True, text=True, timeout=600)
        out = proc.stdout + proc.stderr
        self.assertIn("PACKAGER_FAILED", out)
        self.assertIn("WROTE", out)
        self.assertEqual(summary.read_text(encoding="utf-8"), "released", out)

    # ---- r2 adversary 22e8e96a A1: another run's packet under the same default (stamped) name -----

    # Run A writing its packet under every default name this run could have stamped in the last
    # 30 seconds (PowerShell; $parent is the directory the default packet goes to).
    RUN_A_WRITES_DEFAULT_PACKETS = (
        "$now = (Get-Date).ToUniversalTime();"
        " foreach ($s in 0..30) { [System.IO.File]::WriteAllText((Join-Path $parent ('mlvapp-local-cuda-proof-H-' +"
        " $now.AddSeconds(-$s).ToString('yyyyMMdd-HHmmss') + '.zip')), 'RUN A PACKET') }")

    def package_with_race_in_the_packet_step(self, race: str, *args: str, prelude: str = "") -> subprocess.CompletedProcess:
        """Runs the packager with Compress-Archive shadowed by a function that first runs `race`
        (PowerShell: another process acting AFTER every check of the packet name, r3 adversary
        8520f1a7 A1), then calls the real cmdlet with the packager's own arguments."""
        script = (
            "$ErrorActionPreference = 'Stop'\n"
            "function global:Compress-Archive { param([string[]]$Path, [string]$DestinationPath, [switch]$Force)\n"
            f"  {race}\n"
            "  Microsoft.PowerShell.Archive\\Compress-Archive @PSBoundParameters }\n"
            f"{prelude}\n"
            f"try {{ & {_ps_quote(str(PACKAGER))} -RepoRoot {_ps_quote(str(self.make_stub_repo('')))} "
            # parameter names stay bare (a quoted '-RunRoot' binds as a positional value)
            + " ".join(a if a.startswith("-") else _ps_quote(a) for a in args)
            # one unwrapped line, so a test can look for a full path in it
            + " } catch { [Console]::Out.WriteLine('FAILURE=' + $_.Exception.Message); exit 1 }\n"
        )
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                              capture_output=True, text=True, timeout=600)

    def assert_run_a_packets_kept(self, where: Path, proc: subprocess.CompletedProcess) -> None:
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        packets = sorted(where.glob("mlvapp-local-cuda-proof-H-*.zip"))
        self.assertTrue(packets, out)
        for packet in packets:
            self.assertEqual(packet.read_text(encoding="utf-8"), "RUN A PACKET", f"{packet.name} was replaced\n{out}")
        # r3: the refused run deletes its own held and verified temp archive (r4: a left-behind
        # temporary archive is named in the failure).
        self.assertEqual(sorted(p.name for p in where.iterdir() if p.suffix == ".zip" and "mlvapp-local-cuda-proof-H-" not in p.name),
                         [], out)

    def test_r2_default_packet_written_by_another_run_meanwhile_is_not_replaced(self) -> None:
        # Before the check: the stub summarizer plays run A finishing first.
        run = self.make_run("run-B")
        repo = self.make_stub_repo(
            "if ($Json) { $parent = Split-Path -Parent (Split-Path -Parent $SummaryPath); "
            + self.RUN_A_WRITES_DEFAULT_PACKETS + " }")
        self.assert_run_a_packets_kept(self.tmp, self.package("-RunRoot", str(run), repo=repo))

    def test_r3_default_packet_written_by_another_run_after_the_last_check_is_not_replaced(self) -> None:
        # r3 (adversary 8520f1a7 A1): run A writes its packet AFTER run B's last test of the name,
        # inside the packet step itself; B's rename may not replace it.
        base = self.tmp / "post-check"
        base.mkdir()
        run = base / "run-B"
        run.mkdir()
        (run / "summary.json").write_text(json.dumps(SUMMARY), encoding="utf-8")
        race = f"$parent = {_ps_quote(str(base))}; " + self.RUN_A_WRITES_DEFAULT_PACKETS
        self.assert_run_a_packets_kept(base, self.package_with_race_in_the_packet_step(race, "-RunRoot", str(run)))

    def test_r3_explicit_packet_that_appeared_after_the_last_check_is_not_replaced(self) -> None:
        run = self.make_run("run-explicit")
        packet = self.tmp / "packet.zip"
        race = f"[System.IO.File]::WriteAllText({_ps_quote(str(packet))}, 'RUN A PACKET')"
        proc = self.package_with_race_in_the_packet_step(race, "-RunRoot", str(run), "-PacketPath", str(packet))
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        self.assertEqual(packet.read_text(encoding="utf-8"), "RUN A PACKET", out)
        self.assertEqual(sorted(p.name for p in self.tmp.iterdir() if p.suffix == ".zip"), ["packet.zip"], out)

    def test_r3_explicit_packet_that_existed_at_the_check_is_still_replaced(self) -> None:
        run = self.make_run("run-replace")
        packet = self.tmp / "packet.zip"
        packet.write_text("OLD PACKET", encoding="utf-8")
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(packet), repo=self.make_stub_repo(""))
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        self.assertTrue(packet.read_bytes().startswith(b"PK"), out)
        self.assertEqual(sorted(p.name for p in self.tmp.iterdir() if p.suffix == ".zip"), ["packet.zip"], out)

    def test_r3_read_only_explicit_packet_that_existed_at_the_check_is_still_replaced(self) -> None:
        # r3 adversary 631e8917 A2: the base replaced it (Remove-Item -Force); a bare rename with
        # replace is refused on a read-only destination.
        run = self.make_run("run-readonly")
        packet = self.tmp / "packet.zip"
        packet.write_text("OLD PACKET", encoding="utf-8")
        os.chmod(packet, stat.S_IREAD)
        self.addCleanup(lambda: packet.exists() and os.chmod(packet, stat.S_IREAD | stat.S_IWRITE))
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(packet), repo=self.make_stub_repo(""))
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        self.assertTrue(packet.read_bytes().startswith(b"PK"), out)
        self.assertEqual(sorted(p.name for p in self.tmp.iterdir() if p.suffix == ".zip"), ["packet.zip"], out)

    def test_r3_packet_dir_junction_retargeted_after_compression_cannot_swap_the_packet(self) -> None:
        # r3 adversary 631e8917 A1: after the archive is written, another process plants a foreign
        # file under the temp archive's name in B and retargets the packet's directory junction
        # from A to B before the rename. The rename may not publish B's file, and this run's temp
        # archive may not stay behind in A.
        run = self.make_run("run-junction")
        a = self.tmp / "A"
        b = self.tmp / "B"
        a.mkdir()
        b.mkdir()
        publish = self.tmp / "publish"
        self.make_junction(publish, a)
        race = (
            "$leaf = Split-Path -Leaf $DestinationPath; Microsoft.PowerShell.Archive\\Compress-Archive @PSBoundParameters;"
            f" [System.IO.File]::WriteAllText((Join-Path {_ps_quote(str(b))} $leaf), 'FOREIGN-NOT-A-ZIP');"
            f" [System.IO.Directory]::Delete({_ps_quote(str(publish))}, $false);"
            f" New-Item -ItemType Junction -Path {_ps_quote(str(publish))} -Target {_ps_quote(str(b))} | Out-Null; return")
        proc = self.package_with_race_in_the_packet_step(
            race, "-RunRoot", str(run), "-PacketPath", str(publish / "packet.zip"))
        out = proc.stdout + proc.stderr
        if proc.returncode != 0:
            self.assertIn("Refusing to package", out)
        for d in (a, b):
            packet = d / "packet.zip"
            if packet.exists():
                self.assertTrue(packet.read_bytes().startswith(b"PK"), f"{packet} is not this run's archive\n{out}")
        self.assertEqual([p.name for p in a.iterdir() if p.name.startswith(".mlvapp-proof-packet-")], [], out)
        foreign = [p for p in b.iterdir() if p.name.startswith(".mlvapp-proof-packet-")]
        self.assertEqual(len(foreign), 1, out)
        self.assertEqual(foreign[0].read_text(encoding="utf-8"), "FOREIGN-NOT-A-ZIP", out)

    def test_r3_temp_archive_changed_before_the_rename_is_never_published(self) -> None:
        # r3 adversary 7888b239 A2: another writer changes the temp archive after compression.
        run = self.make_run("run-temp-swap")
        packet = self.tmp / "packet.zip"
        race = ("Microsoft.PowerShell.Archive\\Compress-Archive @PSBoundParameters;"
                " [System.IO.File]::WriteAllText($DestinationPath, 'FOREIGN-NOT-A-ZIP'); return")
        proc = self.package_with_race_in_the_packet_step(race, "-RunRoot", str(run), "-PacketPath", str(packet))
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        self.assertFalse(packet.exists(), out)
        # r4: what is held is not proven to be this run's archive, so it is kept and named.
        self.assertEqual(self.left_temp_named_in_the_failure(proc).read_text(encoding="utf-8"), "FOREIGN-NOT-A-ZIP", out)

    # ---- r4 adversary 37ea0309 A1-A3: a left-behind temporary archive is named in the failure ----

    def left_temp_named_in_the_failure(self, proc: subprocess.CompletedProcess) -> Path:
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        temps = [p for p in self.tmp.iterdir() if p.name.startswith(".mlvapp-proof-packet-")]
        self.assertEqual(len(temps), 1, out)
        failure = [line for line in proc.stdout.splitlines() if line.startswith("FAILURE=")]
        self.assertEqual(len(failure), 1, out)
        self.assertIn(f"left at {temps[0]}", failure[0], out)
        return temps[0]

    def test_r4_a1_duplicate_entry_name_in_the_temp_archive_is_never_published(self) -> None:
        run = self.make_run("run-duplicate")
        packet = self.tmp / "packet.zip"
        race = (
            "Microsoft.PowerShell.Archive\\Compress-Archive @PSBoundParameters;"
            " $files = [ordered]@{};"
            " $z = [System.IO.Compression.ZipFile]::OpenRead($DestinationPath);"
            " foreach ($e in $z.Entries) { $s = $e.Open(); $m = [System.IO.MemoryStream]::new(); $s.CopyTo($m); $s.Dispose();"
            " $files[$e.FullName] = $m.ToArray() }; $z.Dispose();"
            " if (-not $files.Contains('summary.json')) { throw 'no summary.json entry to duplicate' };"
            " [System.IO.File]::Delete($DestinationPath);"
            " $z = [System.IO.Compression.ZipFile]::Open($DestinationPath, 'Create');"
            " $put = { param($n, $b) $s = $z.CreateEntry($n).Open(); $s.Write($b, 0, $b.Length); $s.Dispose() };"
            " & $put 'summary.json' ([System.Text.Encoding]::UTF8.GetBytes('FOREIGN'));"
            " foreach ($n in $files.Keys) { & $put $n $files[$n] }; $z.Dispose(); return")
        proc = self.package_with_race_in_the_packet_step(race, "-RunRoot", str(run), "-PacketPath", str(packet))
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        self.assertIn("repeats the entry name summary.json", out)
        self.assertFalse(packet.exists(), out)
        self.left_temp_named_in_the_failure(proc)

    # ---- r4 adversary 511aadb6 A1-A3 -------------------------------------------------------------

    def test_r4b_a1_packet_replaced_between_the_existence_test_and_the_hold_is_not_replaced(self) -> None:
        run = self.make_run("run-hold-gap")
        packet = self.tmp / "packet.zip"
        packet.write_text("OLD PACKET", encoding="utf-8")
        marker = self.tmp / "run-a-wrote.txt"
        # Another run acts right after the packager's own first existence test of the packet name.
        prelude = (
            "function global:Test-Path { param([string]$LiteralPath, [string]$PathType)\n"
            "  $answer = Microsoft.PowerShell.Management\\Test-Path @PSBoundParameters\n"
            f"  if ($LiteralPath -eq {_ps_quote(str(packet))} -and (Get-PSCallStack)[1].FunctionName -eq '<ScriptBlock>'"
            " -and -not $global:raced) { $global:raced = $true\n"
            f"    try {{ [System.IO.File]::Delete($LiteralPath); [System.IO.File]::WriteAllText($LiteralPath, 'RUN A PACKET');"
            f" [System.IO.File]::WriteAllText({_ps_quote(str(marker))}, 'yes') }} catch {{ }} }}\n"
            "  return $answer }")
        proc = self.package_with_race_in_the_packet_step("", "-RunRoot", str(run), "-PacketPath", str(packet), prelude=prelude)
        out = proc.stdout + proc.stderr
        if marker.exists():
            self.assertNotEqual(proc.returncode, 0, out)
            self.assertIn("Refusing to package", out)
            self.assertEqual(packet.read_text(encoding="utf-8"), "RUN A PACKET", out)
        else:
            self.assertEqual(proc.returncode, 0, out)
            self.assertTrue(packet.read_bytes().startswith(b"PK"), out)

    def test_r4b_a2_existing_explicit_packet_inside_the_run_root_is_still_replaced(self) -> None:
        run = self.make_run("run-inside")
        packet = run / "packet.zip"
        packet.write_text("OLD PACKET", encoding="utf-8")
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(packet), repo=self.make_stub_repo(""))
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, out)
        self.assertTrue(packet.read_bytes().startswith(b"PK"), out)
        self.assertEqual([p.name for p in run.iterdir() if p.suffix == ".zip"], ["packet.zip"], out)

    def test_r4b_a3_directory_entry_that_is_not_an_empty_run_directory_is_never_published(self) -> None:
        for label, name, count, data in (("repeated", "summary.json/", 2, "FOREIGN"), ("file", "summary.json/", 1, ""),
                                         ("backslash", "summary.json\\", 1, ""), ("foreign", "other/", 1, ""),
                                         ("data", "sub/", 1, "FOREIGN"), ("twice", "sub/", 2, "")):
            with self.subTest(label=label):
                self.tmp = Path(self._tmp.name).resolve() / f"case-{label}"
                self.tmp.mkdir()
                run = self.make_run("run")
                (run / "sub").mkdir()
                (run / "sub" / "a.txt").write_text("a", encoding="utf-8")
                packet = self.tmp / "packet.zip"
                race = (
                    "Microsoft.PowerShell.Archive\\Compress-Archive @PSBoundParameters;"
                    " $z = [System.IO.Compression.ZipFile]::Open($DestinationPath, 'Update');"
                    f" foreach ($k in 1..{count}) {{ $s = $z.CreateEntry({_ps_quote(name)}).Open();"
                    f" $b = [System.Text.Encoding]::UTF8.GetBytes({_ps_quote(data)}); $s.Write($b, 0, $b.Length); $s.Dispose() }};"
                    " $z.Dispose(); return")
                proc = self.package_with_race_in_the_packet_step(race, "-RunRoot", str(run), "-PacketPath", str(packet))
                out = proc.stdout + proc.stderr
                self.assertNotEqual(proc.returncode, 0, out)
                self.assertIn("Refusing to package", out)
                self.assertFalse(packet.exists(), out)
                self.left_temp_named_in_the_failure(proc)

    def test_r4b_a3_run_with_an_empty_directory_still_packages(self) -> None:
        run = self.make_run("run-empty-dir")
        (run / "empty").mkdir()
        (run / "outer" / "inner").mkdir(parents=True)
        packet = self.tmp / "packet.zip"
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(packet), repo=self.make_stub_repo(""))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertTrue(packet.read_bytes().startswith(b"PK"))

    def test_r4_a2_temp_archive_another_reader_holds_is_left_and_named(self) -> None:
        run = self.make_run("run-reader")
        packet = self.tmp / "packet.zip"
        race = ("Microsoft.PowerShell.Archive\\Compress-Archive @PSBoundParameters;"
                " $global:reader = [System.IO.File]::Open($DestinationPath, 'Open', 'Read', 'Read'); return")
        proc = self.package_with_race_in_the_packet_step(race, "-RunRoot", str(run), "-PacketPath", str(packet))
        self.assertIn("Refusing to package", proc.stdout + proc.stderr)
        self.assertTrue(self.left_temp_named_in_the_failure(proc).read_bytes().startswith(b"PK"))
        self.assertFalse(packet.exists())

    def test_r4_a3_replacement_left_by_another_process_before_a_compression_failure_is_kept(self) -> None:
        run = self.make_run("run-compress-fails")
        packet = self.tmp / "packet.zip"
        race = ("Microsoft.PowerShell.Archive\\Compress-Archive @PSBoundParameters;"
                " [System.IO.File]::Delete($DestinationPath);"
                " [System.IO.File]::WriteAllText($DestinationPath, 'RUN A PACKET'); throw 'compression failed'")
        proc = self.package_with_race_in_the_packet_step(race, "-RunRoot", str(run), "-PacketPath", str(packet))
        self.assertIn("compression failed", proc.stdout + proc.stderr)
        temp = self.left_temp_named_in_the_failure(proc)
        self.assertEqual(temp.read_text(encoding="utf-8"), "RUN A PACKET")
        self.assertFalse(packet.exists())
        # r5 (adversary 588021d6 A2): the cmdlet's own cleanup is not this run's to vouch for.
        self.assertIn(f"Compress-Archive failed; it may have removed {temp}", proc.stdout)
        self.assertNotIn("this run did not delete it", proc.stdout + proc.stderr)

    # ---- r5 adversary 588021d6 A1-A2 -------------------------------------------------------------

    def assert_link_packet_refused(self, link: Path, proc: subprocess.CompletedProcess) -> None:
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        failure = [line for line in proc.stdout.splitlines() if line.startswith("FAILURE=")]
        self.assertEqual(len(failure), 1, out)
        self.assertIn("Refusing to package", failure[0], out)
        self.assertIn(f"the packet path {link} is a link", failure[0], out)
        self.assertEqual(sorted(p.name for p in link.parent.iterdir() if p.name.startswith(".mlvapp-proof-packet-")), [], out)

    def test_r5_a1_symbolic_link_packet_to_an_old_packet_is_refused_and_the_old_packet_kept(self) -> None:
        # The adversary's exact layout. A host that cannot make a symbolic link FAILS this row.
        run = self.make_run("run")
        saved = self.tmp / "saved"
        publish = self.tmp / "publish"
        saved.mkdir()
        publish.mkdir()
        old = saved / "old.zip"
        old.write_text("OLD PACKET", encoding="utf-8")
        packet = publish / "packet.zip"
        os.symlink(old, packet)
        self.addCleanup(lambda: os.path.lexists(packet) and os.unlink(packet))
        proc = self.package_with_race_in_the_packet_step("", "-RunRoot", str(run), "-PacketPath", str(packet))
        self.assertTrue(old.exists(), "the old packet behind the link was deleted\n" + proc.stdout + proc.stderr)
        self.assertEqual(old.read_text(encoding="utf-8"), "OLD PACKET", proc.stdout + proc.stderr)
        self.assertTrue(packet.is_symlink(), proc.stdout + proc.stderr)
        self.assert_link_packet_refused(packet, proc)

    def test_r5_a1_directory_junction_packet_is_refused_and_its_target_kept(self) -> None:
        run = self.make_run("run-junction-packet")
        target = self.tmp / "target"
        target.mkdir()
        (target / "keep.txt").write_text("KEEP", encoding="utf-8")
        packet = self.tmp / "packet.zip"
        self.make_junction(packet, target)
        proc = self.package_with_race_in_the_packet_step("", "-RunRoot", str(run), "-PacketPath", str(packet))
        self.assert_link_packet_refused(packet, proc)
        self.assertEqual((target / "keep.txt").read_text(encoding="utf-8"), "KEEP", proc.stdout + proc.stderr)
        self.assertEqual([p.name for p in target.iterdir()], ["keep.txt"], proc.stdout + proc.stderr)

    def test_r5_a2_real_compress_archive_failure_never_claims_the_temp_was_not_deleted(self) -> None:
        # A payload dated past the ZIP range (1980-2107) makes the real cmdlet throw mid-archive.
        run = self.make_run("run-2108")
        payload = run / "payload.bin"
        payload.write_text("PAYLOAD", encoding="utf-8")
        # Local time: the cmdlet copies the local LastWriteTime (a UTC 2108-01-01 is 2107 west of UTC).
        when = datetime.datetime(2108, 1, 1, 12).timestamp()
        os.utime(payload, (when, when))
        packet = self.tmp / "packet.zip"
        proc = self.package_with_race_in_the_packet_step("", "-RunRoot", str(run), "-PacketPath", str(packet))
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        failure = [line for line in proc.stdout.splitlines() if line.startswith("FAILURE=")]
        self.assertEqual(len(failure), 1, out)
        self.assertRegex(failure[0], r"Compress-Archive failed; it may have removed "
                         + re.escape(str(self.tmp)) + r"\\\.mlvapp-proof-packet-[0-9a-f]{32}\.zip", out)
        self.assertNotIn("this run did not delete it", out)
        self.assertFalse(packet.exists(), out)

    def test_r4_own_temp_archive_that_cannot_be_deleted_is_left_and_named(self) -> None:
        # A read-only file cannot be deleted through its handle, and the publish is refused because
        # another run's packet is there by then: the failure still names the temp.
        run = self.make_run("run-readonly-temp")
        packet = self.tmp / "packet.zip"
        race = ("Microsoft.PowerShell.Archive\\Compress-Archive @PSBoundParameters;"
                " [System.IO.File]::SetAttributes($DestinationPath, 'ReadOnly');"
                f" [System.IO.File]::WriteAllText({_ps_quote(str(packet))}, 'RUN A PACKET'); return")
        proc = self.package_with_race_in_the_packet_step(race, "-RunRoot", str(run), "-PacketPath", str(packet))
        for temp in self.tmp.glob(".mlvapp-proof-packet-*"):
            self.addCleanup(os.chmod, temp, stat.S_IREAD | stat.S_IWRITE)
        self.assertIn("written by another run", proc.stdout + proc.stderr)
        self.left_temp_named_in_the_failure(proc)
        self.assertEqual(packet.read_text(encoding="utf-8"), "RUN A PACKET")

    def test_r3_explicit_packet_replaced_by_another_run_after_the_check_is_not_replaced(self) -> None:
        # r3 adversary 7888b239 A1: the packet existed at the check, then another run replaced it.
        # Either that replace is blocked (and this run replaces the packet it checked), or the
        # other run's packet stays.
        run = self.make_run("run-replaced")
        packet = self.tmp / "packet.zip"
        packet.write_text("OLD PACKET", encoding="utf-8")
        marker = self.tmp / "run-a-wrote.txt"
        race = (f"try {{ [System.IO.File]::Delete({_ps_quote(str(packet))});"
                f" [System.IO.File]::WriteAllText({_ps_quote(str(packet))}, 'RUN A PACKET');"
                f" [System.IO.File]::WriteAllText({_ps_quote(str(marker))}, 'yes') }} catch {{ }}")
        proc = self.package_with_race_in_the_packet_step(race, "-RunRoot", str(run), "-PacketPath", str(packet))
        out = proc.stdout + proc.stderr
        if marker.exists():
            self.assertNotEqual(proc.returncode, 0, out)
            self.assertIn("Refusing to package", out)
            self.assertEqual(packet.read_text(encoding="utf-8"), "RUN A PACKET", out)
        else:
            self.assertEqual(proc.returncode, 0, out)
            self.assertTrue(packet.read_bytes().startswith(b"PK"), out)

    def test_r3_explicit_packet_dir_retargeted_to_another_runs_packet_is_not_replaced(self) -> None:
        # r3 adversary 7888b239 A1 (junction form): publish -> A held OLD PACKET at the check; the
        # junction moves to B, which holds another run's packet, before the packet step.
        run = self.make_run("run-retarget")
        a = self.tmp / "A"
        b = self.tmp / "B"
        a.mkdir()
        b.mkdir()
        (a / "packet.zip").write_text("OLD PACKET", encoding="utf-8")
        (b / "packet.zip").write_text("RUN A PACKET", encoding="utf-8")
        publish = self.tmp / "publish"
        self.make_junction(publish, a)
        repo = self.make_stub_repo(
            "if ($Json) { [System.IO.Directory]::Delete(" + _ps_quote(str(publish)) + ", $false);"
            " New-Item -ItemType Junction -Path " + _ps_quote(str(publish)) + " -Target " + _ps_quote(str(b))
            + " | Out-Null }")
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(publish / "packet.zip"), repo=repo)
        out = proc.stdout + proc.stderr
        self.assertNotEqual(proc.returncode, 0, out)
        self.assertIn("Refusing to package", out)
        self.assertEqual((b / "packet.zip").read_text(encoding="utf-8"), "RUN A PACKET", out)

    def test_r2_default_packet_name_still_packages(self) -> None:
        run = self.make_run("run-default")
        proc = self.package("-RunRoot", str(run), repo=self.make_stub_repo(""))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        packets = list(self.tmp.glob("mlvapp-local-cuda-proof-H-*.zip"))
        self.assertEqual(len(packets), 1)
        self.assertTrue(packets[0].read_bytes().startswith(b"PK"))

    def test_r2_stub_summarizer_without_a_race_still_packages(self) -> None:
        run = self.make_run("plain-run")
        repo = self.make_stub_repo("")
        packet = self.tmp / "packet.zip"
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(packet), repo=repo)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertTrue(packet.read_bytes().startswith(b"PK"))
        self.assert_summary_intact(run / "summary.json", proc)

    def test_distinct_destinations_still_package(self) -> None:
        run = self.make_run("proof-run")
        packet = self.tmp / "packet.zip"
        proc = self.package("-RunRoot", str(run), "-PacketPath", str(packet))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertTrue(packet.read_bytes().startswith(b"PK"))
        json.loads((run / "proof-report.json").read_text(encoding="utf-8-sig"))

    # ---- A3 seam rows ----------------------------------------------------------------------------

    def run_seam(self, body: str) -> subprocess.CompletedProcess:
        names = ",".join(_ps_quote(n) for n in SEAM_FUNCTIONS)
        script = (
            "$ErrorActionPreference = 'Stop'\n"
            f"$ast = [System.Management.Automation.Language.Parser]::ParseFile({_ps_quote(str(PACKAGER))}, [ref]$null, [ref]$null)\n"
            f"$names = @({names})\n"
            "$found = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $false) |"
            " Where-Object { $_.Name -in $names })\n"
            "if ($found.Count -ne $names.Count) { Write-Output 'SEAM_MISSING'; exit 9 }\n"
            "foreach ($f in $found) { . ([scriptblock]::Create($f.Extent.Text)) }\n"
            + body
        )
        return subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                              capture_output=True, text=True, timeout=300)

    def seam_verdict(self, out_mode: str, summary_mode: str) -> subprocess.CompletedProcess:
        sdir = self.tmp / "summary"
        odir = self.tmp / "out"
        sdir.mkdir()
        odir.mkdir()
        body = (
            "$global:csCalls = [System.Collections.Generic.List[string]]::new()\n"
            "function Get-DirectoryCaseSensitivity { param([string]$Path)\n"
            "  $global:csCalls.Add($Path)\n"
            f"  if ((Split-Path -Leaf $Path) -eq 'out') {{ return {out_mode} }}\n"
            f"  if ((Split-Path -Leaf $Path) -eq 'summary') {{ return {summary_mode} }}\n"
            "  return $false }\n"
            f"$s = {_ps_quote(str(sdir))}; $o = {_ps_quote(str(odir))}\n"
            "try {\n"
            "  Assert-DistinctProofPaths -Paths ([ordered]@{ summary = \"$s\\summary.json\"; markdownReport = \"$o\\report.md\";"
            " jsonReport = \"$o\\report.json\"; manifest = \"$s\\local-cuda-proof-packet-manifest.json\"; packet = \"$o\\REPORT.JSON\" })\n"
            "  Write-Output 'DISTINCT'\n"
            "} catch { Write-Output \"REFUSED $($_.Exception.Message)\" }\n"
            "Write-Output (\"ASKED=\" + (($global:csCalls | ForEach-Object { Split-Path -Leaf $_ }) -join ','))\n"
        )
        return self.run_seam(body)

    def test_a3_seam_case_sensitive_output_dir_keeps_case_twins_distinct(self) -> None:
        proc = self.seam_verdict(out_mode="$true", summary_mode="$false")
        self.assertIn("DISTINCT", proc.stdout, proc.stdout + proc.stderr)
        self.assertIn("out", proc.stdout.split("ASKED=")[-1].split(","))

    def test_a3_seam_case_sensitive_summary_dir_does_not_leak_onto_the_output_dir(self) -> None:
        proc = self.seam_verdict(out_mode="$false", summary_mode="$true")
        self.assertIn("REFUSED", proc.stdout, proc.stdout + proc.stderr)

    def test_a3_seam_unknown_output_dir_sensitivity_fails_closed(self) -> None:
        proc = self.seam_verdict(out_mode="$null", summary_mode="$true")
        self.assertIn("REFUSED", proc.stdout, proc.stdout + proc.stderr)

    def test_r1_a2_a_directory_created_mid_check_does_not_split_one_path_into_two_keys(self) -> None:
        # adversary 8b385e21 A2: another process creates out\new after the JSON report's keys are
        # read and before the packet's. The stub plays that process on its first call.
        run = self.tmp / "run"
        odir = self.tmp / "out"
        run.mkdir()
        odir.mkdir()
        new = odir / "new"
        body = (
            "$global:raced = $false\n"
            "function Get-DirectoryCaseSensitivity { param([string]$Path)\n"
            f"  if (-not $global:raced) {{ $global:raced = $true; New-Item -ItemType Directory -Force -Path {_ps_quote(str(new))} | Out-Null }}\n"
            "  return $false }\n"
            f"$r = {_ps_quote(str(run))}; $n = {_ps_quote(str(new))}\n"
            "try {\n"
            "  Assert-DistinctProofPaths -Paths ([ordered]@{ jsonReport = \"$n\\report.json\"; packet = \"$n\\report.json\";"
            " manifest = \"$r\\local-cuda-proof-packet-manifest.json\" })\n"
            "  Write-Output 'DISTINCT'\n"
            "} catch { Write-Output \"REFUSED $($_.Exception.Message)\" }\n"
        )
        proc = self.run_seam(body)
        self.assertIn("REFUSED", proc.stdout, proc.stdout + proc.stderr)

    def test_a3_seam_real_probe_answers_for_an_ordinary_ntfs_dir(self) -> None:
        body = (
            f"$v = Get-DirectoryCaseSensitivity -Path {_ps_quote(str(self.tmp))}\n"
            "Write-Output (\"CS=\" + $(if ($null -eq $v) { 'unknown' } else { [string]$v }))\n"
        )
        proc = self.run_seam(body)
        self.assertIn("CS=False", proc.stdout, proc.stdout + proc.stderr)


if __name__ == "__main__":
    unittest.main()
