"""UM-SSH-FLEET-KEY-FALLBACK-1: um-ssh.ps1 finds a usable private key on any mesh host, not only the VM.

Resolution order: explicit -KeyPath (never replaced) -> <repo>\\.claude-state\\ssh\\ultra-magnus_id (the VM key)
-> $env:MLV_UM_SSH_KEY -> $env:USERPROFILE\\.ssh\\id_ed25519_fleet. The first existing file wins; with none, the
call fails and the error names every candidate it tried.

No host is contacted: every case runs `-ResolveKeyOnly`, which prints the chosen path and exits before ssh starts
(and -SshPath points at a file that does not exist, so an ssh start would fail the call). No test seam is added to
um-ssh.ps1 for the repo root: each case copies the script into <tmp>\\root\\tools\\profiling\\, so its own
$PSScriptRoot-derived repo root is <tmp>\\root and the real repo's .claude-state is never read or written. The key
files are placeholders written by the test, never real keys.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
UM_SSH = REPO / "tools" / "profiling" / "um-ssh.ps1"
RUN_DEADLINE = 120  # seconds for one cold pwsh start plus the resolution; it never touches the network


@unittest.skipUnless(sys.platform == "win32", "um-ssh.ps1 is Windows-only")
class UmSshKeyFallbackTests(unittest.TestCase):
    def setUp(self):
        self.pwsh = shutil.which("pwsh")
        if not self.pwsh:
            self.skipTest("pwsh not installed")
        self.tmp = Path(tempfile.mkdtemp(prefix="um-ssh-keyfb-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.root = self.tmp / "root"
        self.script = self.root / "tools" / "profiling" / "um-ssh.ps1"
        self.script.parent.mkdir(parents=True)
        shutil.copyfile(UM_SSH, self.script)
        self.profile = self.tmp / "profile"
        self.profile.mkdir()
        self.vm_key = self.root / ".claude-state" / "ssh" / "ultra-magnus_id"
        self.fleet_key = self.profile / ".ssh" / "id_ed25519_fleet"
        self.env_key = self.tmp / "env-key" / "id_from_env"
        self.explicit_key = self.tmp / "explicit dir" / "id_explicit"

    @staticmethod
    def _place(path):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("placeholder, not a key\n", encoding="ascii")
        return path

    def _resolve(self, env_key=None, key_path=None):
        env = dict(os.environ, USERPROFILE=str(self.profile))
        env.pop("MLV_UM_SSH_KEY", None)
        if env_key is not None:
            env["MLV_UM_SSH_KEY"] = str(env_key)
        args = [self.pwsh, "-NoProfile", "-NonInteractive", "-File", str(self.script), "-Command", "x",
                "-ResolveKeyOnly", "-SshPath", str(self.tmp / "no-such-ssh.exe")]
        if key_path is not None:
            args += ["-KeyPath", str(key_path)]
        result = subprocess.run(args, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                                timeout=RUN_DEADLINE, env=env, cwd=str(self.tmp))
        return result.returncode, result.stdout.strip(), result.stdout + result.stderr

    def _assert_chosen(self, expected, **kwargs):
        rc, out, text = self._resolve(**kwargs)
        self.assertEqual(rc, 0, text)
        self.assertEqual(out, str(expected), text)

    def test_a_explicit_key_path_wins_over_every_other_candidate(self):
        for path in (self.vm_key, self.fleet_key, self.env_key, self.explicit_key):
            self._place(path)
        self._assert_chosen(self.explicit_key, env_key=self.env_key, key_path=self.explicit_key)

    def test_a2_a_missing_explicit_key_path_is_never_replaced_by_a_fallback(self):
        for path in (self.vm_key, self.fleet_key, self.env_key):
            self._place(path)
        rc, out, text = self._resolve(env_key=self.env_key, key_path=self.explicit_key)
        self.assertNotEqual(rc, 0, text)
        self.assertIn(str(self.explicit_key), text)
        self.assertNotIn(str(self.fleet_key), out)
        self.assertNotIn(str(self.vm_key), out)

    def test_b_env_key_is_chosen_without_a_key_path_or_a_vm_key(self):
        self._place(self.env_key)
        self._place(self.fleet_key)
        self._assert_chosen(self.env_key, env_key=self.env_key)

    def test_c_fleet_key_is_chosen_when_neither_vm_nor_env_key_exists(self):
        self._place(self.fleet_key)
        self._assert_chosen(self.fleet_key)

    def test_c2_an_env_key_that_does_not_exist_falls_through_to_the_fleet_key(self):
        self._place(self.fleet_key)
        self._assert_chosen(self.fleet_key, env_key=self.env_key)

    def test_d_with_no_key_anywhere_the_call_fails_and_names_every_candidate(self):
        rc, out, text = self._resolve(env_key=self.env_key)
        self.assertNotEqual(rc, 0, text)
        for candidate in (self.vm_key, self.env_key, self.fleet_key):
            self.assertIn(str(candidate), text)

    def test_d2_an_unset_env_key_is_named_as_unset_in_the_error(self):
        rc, out, text = self._resolve()
        self.assertNotEqual(rc, 0, text)
        self.assertIn("MLV_UM_SSH_KEY", text)
        self.assertIn(str(self.vm_key), text)
        self.assertIn(str(self.fleet_key), text)

    def test_e_a_present_vm_key_still_wins_over_both_fallbacks(self):
        for path in (self.vm_key, self.fleet_key, self.env_key):
            self._place(path)
        self._assert_chosen(self.vm_key, env_key=self.env_key)

    def test_header_no_longer_says_vm_only(self):
        text = UM_SSH.read_text(encoding="utf-8")
        self.assertNotIn("# RUN ON THE VM.", text)
        self.assertIn("id_ed25519_fleet", text)


if __name__ == "__main__":
    unittest.main()
