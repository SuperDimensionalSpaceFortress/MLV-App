"""Exercise the Windows kit selection with disposable plugin stand-ins."""
import os
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(shutil.which("pwsh"), "requires PowerShell 7")
class ProfilePlatform(unittest.TestCase):
    @unittest.skipUnless(os.name == "nt", "Windows publication handles")
    def test_manifest_refuses_late_plugin_removal_or_rewrite(self):
        with tempfile.TemporaryDirectory() as tmp:
            package = Path(tmp) / "test-tag"
            package.mkdir()
            target = package / "platforms"
            target.mkdir()
            script = package / "publish.ps1"
            build = (ROOT / "tools/build-release.ps1").read_text()
            begin = build.index("$dest = (Resolve-Path -LiteralPath $dest).Path")
            mutate = build.index("$destExe = Join-Path", begin)
            start = build.index("$ffmpegHold = Open-PinnedFileHold")
            end = build.index('Write-Host "OK -> $destExe"', start)
            script.write_text(r"""
$ErrorActionPreference = 'Stop'
$SourceRoot = $env:REPO
Import-Module (Join-Path $SourceRoot 'tools/release-runtime-admission.psm1') -Force
$dest = $PSScriptRoot
$OutRoot = Split-Path $dest
$tag = 'test-tag'
""" + build[begin:mutate] + r"""
$ffmpegExePath = Join-Path $dest 'ffmpeg.exe'
$deploy = @{ ffmpegExe = @{sha256=(Get-FileHash $ffmpegExePath).Hash; bytes=3}; qtPlatforms=@{} }
foreach ($name in 'windows','offscreen') {
    $file = Join-Path $dest "platforms/q$name.dll"
    $deploy.qtPlatforms[$name] = (Get-FileHash $file).Hash
    if ($env:REMOVE_PLUGIN -eq $name) { [IO.File]::Delete($file) }
    if ($env:REPLACE_PLUGIN -eq $name) { [IO.File]::WriteAllText($file, 'bad') }
}
if ($env:REMOVE_PLUGIN -eq 'ffmpeg') { [IO.File]::Delete($ffmpegExePath) }
$manifest = @{ deploy = $deploy }
""" + build[start:end])
            manifest = package / "build-manifest.json"
            for remove, replace in (("offscreen", ""), ("windows", ""), ("", "windows"),
                                    ("", "offscreen"), ("ffmpeg", ""), ("", "")):
                with self.subTest(remove=remove, replace=replace):
                    for name in ("windows", "offscreen"):
                        (target / f"q{name}.dll").write_bytes(b"kit")
                    (package / "ffmpeg.exe").write_bytes(b"ffx")
                    manifest.write_text('{"selfContained":true}')
                    proc = subprocess.run(["pwsh", "-NoProfile", "-File", str(script)], capture_output=True,
                                          timeout=25, env=dict(os.environ, REPO=str(ROOT),
                                          REMOVE_PLUGIN=remove, REPLACE_PLUGIN=replace))
                    expected = not (remove or replace)
                    self.assertEqual(manifest.is_file(), expected, proc.stderr)
                    self.assertEqual(proc.returncode == 0, expected, proc.stderr)
                    if expected:
                        self.assertIn('qtPlatforms', manifest.read_text(encoding='utf-8-sig'))

    def test_only_matched_plugins_can_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            kit = Path(tmp) / "a kit"
            package = Path(tmp) / "app"
            source = kit / "plugins" / "platforms"
            target = package / "platforms"
            for d in (source, target, kit / "bin"):
                d.mkdir(parents=True)
            script = ROOT / "tools" / "Install-QtProfilePlatform.ps1"

            def launch():
                return subprocess.run(["pwsh", "-NoProfile", "-File", str(script),
                                       "-QtBin", str(kit / "bin"), "-Package", str(package)],
                                      capture_output=True, timeout=20).returncode

            for d in (source, target):
                (d / "qwindows.dll").write_bytes(b"windows")
            self.assertNotEqual(launch(), 0)
            (source / "qoffscreen.dll").write_bytes(b"offscreen")
            self.assertEqual(launch(), 0)
            self.assertEqual((target / "qoffscreen.dll").read_bytes(), b"offscreen")
            (target / "qoffscreen.dll").unlink()
            # PowerShell provider cwd and .NET's process cwd can differ.
            subprocess.run(["pwsh", "-NoProfile", "-Command",
                            "Set-Location -LiteralPath $env:CASE_ROOT; "
                            "& $env:DEPLOY -QtBin './a kit/bin' -Package ./app"],
                           env=dict(os.environ, CASE_ROOT=tmp, DEPLOY=str(script)),
                           capture_output=True, check=True, timeout=20)
            self.assertEqual((target / "qoffscreen.dll").read_bytes(), b"offscreen")
            self.assertEqual(launch(), 0)
            (target / "qwindows.dll").write_bytes(b"wrong")
            self.assertNotEqual(launch(), 0)
            (target / "qwindows.dll").write_bytes(b"windows")
            (target / "qoffscreen.dll").write_bytes(b"wrong")
            self.assertNotEqual(launch(), 0)
            self.assertEqual((target / "qoffscreen.dll").read_bytes(), b"wrong")
            build = (ROOT / "tools/build-release.ps1").read_text()
            self.assertLess(build.index("Install-QtProfilePlatform.ps1"),
                            build.index("Start-Process -FilePath $destExe"))
            self.assertIn("ResolveLinkTarget", build)
            self.assertIn("--long --abbrev=40", build)
            if os.name == "nt":
                real_root = Path(tmp) / "real-out"
                real_root.mkdir()
                junc_root = Path(tmp) / "junc-out"
                subprocess.run(["cmd", "/c", "mklink", "/J", str(junc_root), str(real_root)],
                               capture_output=True, check=True)
                self.assertEqual(os.path.realpath(junc_root / "pkg"), os.path.realpath(real_root / "pkg"))
                lock_src = build[build.index("function Enter-BuildPackageLock"):build.index("$dest = Join-Path $OutRoot $tag")]
                probe_ps1 = Path(tmp) / "lock_probe.ps1"
                probe_ps1.write_text(
                    lock_src + "\n"
                    "$l = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                    "if (-not $l.held) { throw 'lock not held' }\n"
                    "if ($env:RELEASING_FLAG -and -not (Test-Path -LiteralPath $env:RELEASING_FLAG)) { throw 'contender acquired before holder released' }\n"
                    "Exit-BuildPackageLock -LockState $l\n",
                    encoding="utf-8",
                )
                subprocess.run(["pwsh", "-NoProfile", "-File", str(probe_ps1)],
                               env=dict(os.environ, LOCK_DEST=str(junc_root / "pkg")),
                               capture_output=True, check=True, timeout=20)
                hold_ps1 = Path(tmp) / "lock_hold.ps1"
                hold_ps1.write_text(
                    lock_src + "\n"
                    "$l = Enter-BuildPackageLock -DestPath $env:LOCK_DEST\n"
                    "if (-not $l.held) { throw 'holder failed' }\n"
                    "Set-Content -LiteralPath $env:READY_FLAG -Value 'held'\n"
                    "Start-Sleep -Milliseconds 3500\n"
                    "Set-Content -LiteralPath $env:RELEASING_FLAG -Value 'releasing'\n"
                    "Exit-BuildPackageLock -LockState $l\n",
                    encoding="utf-8",
                )
                ready_flag = Path(tmp) / "held.flag"
                releasing_flag = Path(tmp) / "releasing.flag"
                holder = subprocess.Popen(
                    ["pwsh", "-NoProfile", "-File", str(hold_ps1)],
                    env=dict(os.environ, LOCK_DEST=str(real_root / "pkg"),
                             READY_FLAG=str(ready_flag), RELEASING_FLAG=str(releasing_flag)),
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                )
                try:
                    for _ in range(100):
                        if ready_flag.exists():
                            break
                        time.sleep(0.05)
                    self.assertTrue(ready_flag.exists(), "holder did not acquire lock")
                    subprocess.run(["pwsh", "-NoProfile", "-File", str(probe_ps1)],
                                   env=dict(os.environ, LOCK_DEST=str(junc_root / "pkg"),
                                            RELEASING_FLAG=str(releasing_flag)),
                                   capture_output=True, check=True, timeout=20)
                finally:
                    holder.wait(timeout=20)
                    self.assertEqual(holder.returncode, 0)
