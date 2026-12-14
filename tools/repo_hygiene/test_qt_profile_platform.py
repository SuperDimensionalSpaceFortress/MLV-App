"""Exercise the Windows kit selection with disposable plugin stand-ins."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(shutil.which("pwsh"), "requires PowerShell 7")
class ProfilePlatform(unittest.TestCase):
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
