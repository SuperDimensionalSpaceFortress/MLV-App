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
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
UM_SSH = REPO / "tools" / "profiling" / "um-ssh.ps1"
RUN_DEADLINE = 120  # seconds for one cold pwsh start plus the resolution (only the TEST-NET UNC cases touch the network)
UNC_KEY = "\\\\192.0.2.1\\um-ssh-test\\id"  # TEST-NET-1 (RFC 5737): no host answers, so the SMB stat stalls or fails

# Every child writes UTF-8 and this process decodes UTF-8, so the host code page decides neither side. (Hosted shard
# 7/8: a child on code page 65001 wrote U+200D as UTF-8 and the parent read it as cp1252, which has no byte 0x8D.) The
# child's two console writers are replaced; [Console]::OutputEncoding is not set, because that setter changes the code
# page of the console the whole test run shares.
UTF8_CHILD = ("& { $u = New-Object System.Text.UTF8Encoding $false; "
              "$o = New-Object System.IO.StreamWriter([Console]::OpenStandardOutput(), $u); $o.AutoFlush = $true; "
              "[Console]::SetOut($o); "
              "$e = New-Object System.IO.StreamWriter([Console]::OpenStandardError(), $u); $e.AutoFlush = $true; "
              "[Console]::SetError($e) }; ")


def _run_child(args, **kwargs):
    """Run one child and read it as UTF-8. Every child here runs UTF8_CHILD first (inline, or through _utf8_file)."""
    return subprocess.run(args, stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8", **kwargs)


def _long_path(path):
    """Expand 8.3 short names (C:\\Users\\RUNNER~1 on a hosted runner) the way .NET GetFullPath does.

    um-ssh.ps1 prints the key through GetFullPath, which expands a short name to its long form; tempfile hands back
    TEMP as the host spells it. Without this the expected and printed paths differ on a short-name TEMP (r4: hosted
    CI shard 6/8, failures=38). GetLongPathNameW, not Path.resolve(): resolve() would also follow junctions, which
    GetFullPath never does.
    """
    return Path(_path_name_call("GetLongPathNameW", path))


def _short_path(path):
    return Path(_path_name_call("GetShortPathNameW", path))


def _path_name_call(api, path):
    import ctypes
    from ctypes import wintypes
    fn = getattr(ctypes.WinDLL("kernel32", use_last_error=True), api)
    fn.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, wintypes.DWORD]
    fn.restype = wintypes.DWORD
    size = fn(str(path), None, 0)
    if not size:
        raise OSError(ctypes.get_last_error(), api + " failed", str(path))
    buf = ctypes.create_unicode_buffer(size)
    if not fn(str(path), buf, size):
        raise OSError(ctypes.get_last_error(), api + " failed", str(path))
    return buf.value


@unittest.skipUnless(sys.platform == "win32", "um-ssh.ps1 is Windows-only")
class UmSshKeyFallbackTests(unittest.TestCase):
    def setUp(self):
        self.pwsh = shutil.which("pwsh")
        if not self.pwsh:
            self.skipTest("pwsh not installed")
        self.tmp = Path(tempfile.mkdtemp(prefix="um-ssh-keyfb-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.tmp = _long_path(self.tmp)  # a short-name TEMP must not leak into the expected paths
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

    def _resolve(self, env_key=None, key_path=None, profile=None, extra=(), eap_stop=False, shell=None,
                 resolve_only=True, ssh_path=None):
        env = dict(os.environ, USERPROFILE=str(profile if profile is not None else self.profile))
        env.pop("MLV_UM_SSH_KEY", None)
        if env_key is not None:
            env["MLV_UM_SSH_KEY"] = str(env_key)
        script_args = ["-Command", "x"] + (["-ResolveKeyOnly"] if resolve_only else [])
        script_args += ["-SshPath", str(ssh_path or (self.tmp / "no-such-ssh.exe"))] + list(extra)
        if key_path is not None:
            script_args += ["-KeyPath", str(key_path)]
        if eap_stop:
            # A caller that runs um-ssh under ErrorActionPreference=Stop (adversary A1).
            # Parameter names stay bare (a quoted '-Name' is a positional value under -Command); values are quoted.
            quoted = " ".join(a if a.startswith("-") else "'" + a.replace("'", "''") + "'" for a in script_args)
            inner = "$ErrorActionPreference = 'Stop'; & '%s' %s; exit $LASTEXITCODE" % (str(self.script).replace("'", "''"), quoted)
            args = [shell or self.pwsh, "-NoProfile", "-NonInteractive", "-Command", UTF8_CHILD + inner]
        else:
            args = [shell or self.pwsh, "-NoProfile", "-NonInteractive", "-File", self._utf8_file(self.script)] + script_args
        result = _run_child(args, timeout=RUN_DEADLINE, env=env, cwd=str(self.tmp))
        return result.returncode, result.stdout.strip(), result.stdout + result.stderr

    def _utf8_file(self, script):
        """The -File form of UTF8_CHILD: a wrapper that replaces the writers, then runs `script` with the same
        arguments (@args keeps parameter names as names) and passes its exit code on."""
        wrapper = self.tmp / ("utf8-" + Path(script).name)
        wrapper.write_text(UTF8_CHILD + "\n& '%s' @args\n$ok = $?\n"
                           "if ($null -eq $LASTEXITCODE) { exit [int](-not $ok) }\nexit $LASTEXITCODE\n"
                           % str(script).replace("'", "''"), encoding="utf-8-sig")
        return str(wrapper)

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

    # ---- adversary r1 (sol) A1-A4 -------------------------------------------------------------------

    def test_A1_a_bad_userprofile_never_blocks_an_existing_env_key(self):
        """A1: an eager Join-Path on USERPROFILE threw (DriveNotFound) before the env key was looked at."""
        self._place(self.env_key)
        bad_profile = "NO_SUCH_UM_DRIVE:\\profile"
        for eap_stop in (False, True):
            with self.subTest(eap_stop=eap_stop):
                rc, out, text = self._resolve(env_key=self.env_key, profile=bad_profile, eap_stop=eap_stop)
                self.assertEqual(rc, 0, text)
                self.assertEqual(out, str(self.env_key), text)

    def test_A1_a_bad_userprofile_with_no_key_fails_cleanly_and_names_it(self):
        rc, out, text = self._resolve(profile="NO_SUCH_UM_DRIVE:\\profile", eap_stop=True)
        self.assertEqual(rc, 1, text)
        self.assertIn("private key not found", text)
        self.assertIn("NO_SUCH_UM_DRIVE", text)

    def test_A2_a_non_filesystem_provider_path_is_not_a_key_file(self):
        """A2: Test-Path -PathType Leaf accepted Env:COMSPEC; only a real filesystem file may be chosen."""
        self._place(self.fleet_key)
        for provider_path in ("Env:COMSPEC", "Variable:PSHOME", "Function:prompt"):
            with self.subTest(env_key=provider_path):
                self._assert_chosen(self.fleet_key, env_key=provider_path)

    def test_A2_a_directory_is_not_a_key_file(self):
        self._place(self.fleet_key)
        (self.tmp / "a-dir").mkdir()
        self._assert_chosen(self.fleet_key, env_key=self.tmp / "a-dir")

    def test_A2_a_relative_key_path_resolves_against_the_callers_location(self):
        self._place(self.tmp / "rel" / "id_rel")
        rc, out, text = self._resolve(key_path=Path("rel") / "id_rel")
        self.assertEqual(rc, 0, text)
        self.assertEqual(out, str(self.tmp / "rel" / "id_rel"), text)

    def test_A3_key_resolution_counts_against_the_wall_clock_bound(self):
        """A3: existence checks ran before the stopwatch, so a stalled UNC stat outlived -TimeoutSeconds.

        \\\\192.0.2.1 is TEST-NET-1 (RFC 5737): no host answers, and on Windows the SMB stat stalls ~18 s before it
        returns False. With a 3 s bound the call must end by the bound (exit 124 and a TIMEOUT reason). A host
        whose stack fails that stat fast may instead resolve the fleet key (exit 0); either way it must be quick.
        """
        self._place(self.fleet_key)
        bound = 3
        started = time.monotonic()
        rc, out, text = self._resolve(env_key="\\\\192.0.2.1\\um-ssh-test\\id", extra=["-TimeoutSeconds", str(bound)])
        elapsed = time.monotonic() - started
        self.assertLess(elapsed, bound + 9, "resolution took %.1f s for a %d s bound\n%s" % (elapsed, bound, text))
        if rc == 0:
            self.assertEqual(out, str(self.fleet_key), text)
        else:
            self.assertEqual(rc, 124, text)
            self.assertIn("um-ssh TIMEOUT: wall-clock bound of %d s" % bound, text)
            self.assertIn("resolving the private key", text)

    def test_A4_a_control_character_in_a_candidate_keeps_the_error_one_line(self):
        rc, out, text = self._resolve(env_key="missing\nkey\rmore")
        self.assertEqual(rc, 1, text)
        error_lines = [line for line in text.splitlines() if line.strip()]
        self.assertEqual(len(error_lines), 1, text)
        self.assertIn("private key not found", error_lines[0])

    # ---- adversary r1 pass 2 (sol) A1-A3 ------------------------------------------------------------

    def test_P2A1_a_home_relative_key_path_still_expands_tilde(self):
        """P2 A1: the base Test-Path expanded ~; GetFullPath alone treated it as a literal folder name."""
        self._place(self.fleet_key)
        for spelled in ("~/.ssh/id_ed25519_fleet", "~\\.ssh\\id_ed25519_fleet"):
            with self.subTest(key_path=spelled):
                self._assert_chosen(self.fleet_key, key_path=spelled)
        self._place(self.env_key)
        with self.subTest(env_key="~ form"):
            self._assert_chosen(self.fleet_key, env_key="~/.ssh/id_ed25519_fleet")

    def test_P2A2_a_stalled_receipt_path_cannot_hold_the_call_past_the_bound(self):
        """P2 A2: after a resolution timeout the receipt write to an unreachable UNC ran unbounded.

        r2 A5: a fleet key is placed, so a host that fails the TEST-NET stat fast resolves it (exit 0) instead of
        failing with exit 1 for want of any key.
        """
        self._place(self.fleet_key)
        bound = 3
        started = time.monotonic()
        rc, out, text = self._resolve(env_key=UNC_KEY,
                                      extra=["-TimeoutSeconds", str(bound), "-ReceiptPath", "\\\\192.0.2.1\\um-ssh-test\\receipt.json"])
        elapsed = time.monotonic() - started
        self.assertLess(elapsed, bound + 9, "the call took %.1f s for a %d s bound\n%s" % (elapsed, bound, text))
        if rc == 0:
            self.assertEqual(out, str(self.fleet_key), text)
        else:
            self.assertEqual(rc, 124, text)
            self.assertIn("um-ssh TIMEOUT: wall-clock bound of %d s" % bound, text)

    # ---- adversary r1 pass 3 (sol), fixed in r2 -------------------------------------------------------

    def test_R2A1_windows_powershell_51_resolves_every_candidate_kind(self):
        """r2 A1: the two-argument GetFullPath is .NET Core only, so Windows PowerShell 5.1 read every key as missing."""
        winps = shutil.which("powershell")
        if not winps:
            self.skipTest("Windows PowerShell 5.1 (powershell.exe) not installed")
        self._place(self.fleet_key)
        self._place(self.env_key)
        self._place(self.explicit_key)
        self._place(self.tmp / "rel" / "id_rel")
        cases = [
            ("explicit absolute -KeyPath", dict(key_path=self.explicit_key), self.explicit_key),
            ("relative -KeyPath", dict(key_path=Path("rel") / "id_rel"), self.tmp / "rel" / "id_rel"),
            ("~ -KeyPath", dict(key_path="~\\.ssh\\id_ed25519_fleet"), self.fleet_key),
            ("MLV_UM_SSH_KEY", dict(env_key=self.env_key), self.env_key),
            ("fleet key fallback", dict(), self.fleet_key),
            ("provider path is not a key", dict(env_key="Env:COMSPEC"), self.fleet_key),
        ]
        for name, kwargs, expected in cases:
            with self.subTest(case=name):
                self._assert_chosen(expected, shell=winps, **kwargs)
        self._place(self.vm_key)
        with self.subTest(case="VM key wins"):
            self._assert_chosen(self.vm_key, shell=winps, env_key=self.env_key)

    def test_R2A2_every_step_after_a_bounded_wait_rechecks_the_deadline(self):
        """r2 A2: the remaining budget went stale between a Wait and the next step, so expired work could still
        print a key (exit 0) or start ssh. The deadline is re-read after each bounded existence check, before the
        -ResolveKeyOnly print and immediately before ssh starts.

        A source pin: no local file operation is slow enough to land a check across the bound deterministically.
        """
        lines = UM_SSH.read_text(encoding="utf-8").splitlines()
        code = [l.strip() for l in lines if l.strip() and not l.strip().startswith("#")]

        def previous_code_line(predicate):
            idx = next(i for i, l in enumerate(code) if predicate(l))
            return code[idx - 1]

        # r8: the blocking wait goes through Wait-UmSshTaskFor (the fake-clock seam of test_R8_B3, which also proves the
        # re-check by behaviour: its 'no deadline re-check' mutant must disagree with the oracle).
        wait_lines = [l for l in code if l.startswith("if (-not $done")]
        self.assertEqual(len(wait_lines), 1, wait_lines)
        self.assertIn("Test-UmSshExpired", wait_lines[0], "the existence check must re-read the clock after its Wait")
        self.assertIn("Test-UmSshExpired", previous_code_line(lambda l: l.startswith("if ($ResolveKeyOnly)")))
        self.assertIn("Test-UmSshExpired", previous_code_line(lambda l: "[System.Diagnostics.Process]::Start(" in l))

    def test_R2A3_a_resolution_timeout_writes_no_receipt_and_ends_by_the_bound(self):
        """r2 A3/A4: the resolution-timeout receipt (an r1 addition) brought unbounded UNC I/O and a literal ~ with
        it. r2 drops it: a resolution timeout started no ssh process, so it reports on stderr only and exits 124."""
        self._place(self.fleet_key)
        receipt = self.tmp / "receipt.json"
        bound = 2
        started = time.monotonic()
        rc, out, text = self._resolve(env_key=UNC_KEY, extra=["-TimeoutSeconds", str(bound), "-ReceiptPath", str(receipt)])
        elapsed = time.monotonic() - started
        self.assertLess(elapsed, bound + 9, "the call took %.1f s for a %d s bound\n%s" % (elapsed, bound, text))
        if rc == 0:
            self.assertEqual(out, str(self.fleet_key), text)
            self.skipTest("this host failed the TEST-NET UNC stat fast; no resolution timeout happened")
        self.assertEqual(rc, 124, text)
        self.assertIn("resolving the private key", text)
        self.assertFalse(receipt.exists(), "a resolution timeout must not write a receipt\n" + text)

    def test_R2A4_an_ssh_timeout_receipt_still_expands_tilde(self):
        """r2 A4: r1's receipt writer used GetFullPath, which treats ~ literally; the base Set-Content expanded it."""
        self._place(self.fleet_key)
        fake_ssh = self.tmp / "hung-ssh.cmd"
        fake_ssh.write_text("@ping -n 120 127.0.0.1 >nul\r\n", encoding="ascii")
        started = time.monotonic()
        rc, out, text = self._resolve(resolve_only=False, ssh_path=fake_ssh,
                                      extra=["-TimeoutSeconds", "2", "-ReceiptPath", "~\\um-timeout.json"])
        elapsed = time.monotonic() - started
        self.assertEqual(rc, 124, text)
        self.assertLess(elapsed, 60, text)
        receipt = self.profile / "um-timeout.json"
        self.assertTrue(receipt.is_file(), "no receipt under the home folder\n" + text)
        self.assertFalse((self.tmp / "~").exists(), "~ was taken as a literal folder name")
        self.assertIn("ssh still running", receipt.read_text(encoding="ascii"))

    def test_P2A3_unicode_line_separators_keep_the_error_one_line(self):
        for sep in (" ", " ", "\u0085"):
            with self.subTest(sep=repr(sep)):
                rc, out, text = self._resolve(env_key="missing" + sep + "key")
                self.assertEqual(rc, 1, text)
                self.assertEqual(len([line for line in text.splitlines() if line.strip()]), 1, repr(text))

    # ---- adversary r2 pass 1 (sol) on 054b9d5e ------------------------------------------------------

    def test_R2P1A1_an_illegal_char_userprofile_never_blocks_an_existing_env_key(self):
        """r2 pass 1 A1: on Windows PowerShell 5.1, Path.Combine threw on USERPROFILE='C:\\bad"profile' while the
        candidate list was built, so the existing MLV_UM_SSH_KEY was never tried."""
        self._place(self.env_key)
        shells = [("pwsh", None)]
        winps = shutil.which("powershell")
        if winps:
            shells.append(("powershell 5.1", winps))
        for label, shell in shells:
            for eap_stop in (False, True):
                with self.subTest(shell=label, eap_stop=eap_stop):
                    rc, out, text = self._resolve(env_key=self.env_key, profile='C:\\bad"profile', shell=shell,
                                                  eap_stop=eap_stop)
                    self.assertEqual(rc, 0, text)
                    self.assertEqual(out, str(self.env_key), text)

    def test_R2P1A2_the_script_is_pure_ascii(self):
        """r2 pass 1 A2: the script has no BOM, so Windows PowerShell 5.1 decodes it as ANSI. Literal U+2028/U+2029
        in the one-line formatter became three cp1252 characters each (letting U+2028 through and turning a euro
        sign into '?'). An ASCII-only file reads the same on both hosts; the separators are regex escapes."""
        data = UM_SSH.read_bytes()
        offenders = [(i, b) for i, b in enumerate(data) if b > 127]
        self.assertEqual(offenders, [], "non-ASCII bytes in um-ssh.ps1")
        self.assertIn(r"\u2028\u2029", data.decode("ascii"))

    def test_R2P2A1_an_explicit_empty_key_path_is_never_replaced_by_a_fallback(self):
        """r2 pass 2 A1: `-KeyPath ''` (or $null) was read as "not given", so a fallback key was chosen."""
        for path in (self.vm_key, self.fleet_key, self.env_key):
            self._place(path)
        for spelled in ("''", "$null"):
            with self.subTest(key_path=spelled):
                inner = "& '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath %s; exit $LASTEXITCODE" % (
                    str(self.script).replace("'", "''"), spelled)
                env = dict(os.environ, USERPROFILE=str(self.profile), MLV_UM_SSH_KEY=str(self.env_key))
                result = _run_child([self.pwsh, "-NoProfile", "-NonInteractive", "-Command", UTF8_CHILD + inner],
                                    timeout=RUN_DEADLINE, env=env, cwd=str(self.tmp))
                text = result.stdout + result.stderr
                self.assertEqual(result.returncode, 1, text)
                self.assertEqual(result.stdout.strip(), "", text)
                self.assertIn("-KeyPath (empty)", text)

    # ---- adversary r2 pass on 56023fc1 (sol) A1 + advisory A2, fixed in r3 ------------------------------

    @staticmethod
    def _unmapped_letter():
        for letter in "QRSTUVWXYJKLMNOP":
            if not os.path.exists(letter + ":\\"):
                return letter
        return None

    def _traced(self, script_args, env_extra=None):
        """Run um-ssh.ps1 under Trace-Command (PathResolution, LocationGlobber), the session path API's own
        tracer, and return (rc, stdout+stderr, trace text). A recording seam with no change to the script."""
        trace = self.tmp / ("trace-%d.txt" % len(list(self.tmp.glob("trace-*.txt"))))
        quoted = " ".join(a if a.startswith("-") else "'" + a.replace("'", "''") + "'" for a in script_args)
        inner = ("Trace-Command -Name PathResolution,LocationGlobber -FilePath '%s' -Expression { & '%s' %s }; "
                 "exit $LASTEXITCODE") % (str(trace).replace("'", "''"), str(self.script).replace("'", "''"), quoted)
        env = dict(os.environ, USERPROFILE=str(self.profile))
        env.pop("MLV_UM_SSH_KEY", None)
        env.update(env_extra or {})
        result = _run_child([self.pwsh, "-NoProfile", "-NonInteractive", "-Command", UTF8_CHILD + inner],
                            timeout=RUN_DEADLINE, env=env, cwd=str(self.tmp))
        text = result.stdout + result.stderr
        self.assertTrue(trace.is_file(), "Trace-Command wrote no trace file\n" + text)
        return result.returncode, text, trace.read_text(encoding="utf-8", errors="replace")

    def test_R3A1_control_the_trace_records_the_session_path_api(self):
        """Control for the R3A1 negatives: a provider-qualified key still goes through the session path API, and
        the trace shows it. Without this, an empty trace would pass the negatives vacuously. (HARDEN-1: a plain
        relative key no longer reaches the session API, so the control uses the FileSystem:: spelling.)"""
        rc, text, trace = self._traced(["-Command", "x", "-ResolveKeyOnly", "-SshPath", "none.exe",
                                        "-KeyPath", "FileSystem::rel\\um_r3_control_marker"])
        self.assertEqual(rc, 1, text)
        self.assertIn("um_r3_control_marker", trace)

    def test_R3A1_a_rooted_drive_letter_or_unc_key_never_reaches_the_session_path_api(self):
        """r2 pass 6 A1: GetUnresolvedProviderPathFromPSPath ran before the bounded File.Exists wait. For a drive
        letter that is not a PSDrive it auto-mounts the drive (a volume lookup that a stalled share holds past
        -TimeoutSeconds). A rooted drive-letter path, a drive-relative path on such a letter and a UNC path are
        resolved as strings only; the trace must not show the session API looking at them."""
        letter = self._unmapped_letter()
        if not letter:
            self.skipTest("no unmapped drive letter on this host")
        unc = "\\\\localhost\\um_r3_no_share\\um_r3_unc_marker_id"
        cases = [
            ("env rooted", ["-Command", "x"], {"MLV_UM_SSH_KEY": letter + ":\\um_r3_env_marker\\id"}),
            ("explicit rooted", ["-Command", "x", "-KeyPath", letter + ":\\um_r3_kp_marker\\id"], {}),
            # HARDEN-1: a drive-relative path on a letter that is not the location's drive now goes to the session
            # API on a bounded worker (only the session knows that drive's location); test_H4_a_stalled_session_
            # lookup_ends_by_the_bound pins that bound, so the drive-relative case left this negative list.
            ("env forward-slash rooted", ["-Command", "x"], {"MLV_UM_SSH_KEY": letter + ":/um_r3_fwd_marker/id"}),
            ("explicit UNC", ["-Command", "x", "-KeyPath", unc], {}),
            ("env UNC", ["-Command", "x"], {"MLV_UM_SSH_KEY": unc}),
        ]
        for name, args, env_extra in cases:
            with self.subTest(case=name):
                rc, text, trace = self._traced(args + ["-ResolveKeyOnly", "-SshPath", "none.exe",
                                                       "-TimeoutSeconds", "30"], env_extra)
                self.assertEqual(rc, 1, text)
                self.assertIn("private key not found", text)
                hits = [l for l in trace.splitlines()
                        if "um_r3_" in l or l.rstrip().endswith("Drive Name: " + letter)]
                self.assertEqual(hits, [], "the session path API looked at the key path\n" + text)

    def test_R3A1_sibling_the_temp_folder_is_joined_as_a_string(self):
        """Sibling sweep: line 44 joined the known_hosts folder onto GetTempPath() with Join-Path, which looks up
        the drive (and auto-mounts it) before the key is resolved under the bound."""
        letter = self._unmapped_letter()
        if not letter:
            self.skipTest("no unmapped drive letter on this host")
        self._place(self.fleet_key)
        temp = letter + ":\\um_r3_temp_marker\\"
        rc, text, trace = self._traced(["-Command", "x", "-ResolveKeyOnly", "-SshPath", "none.exe"],
                                       {"TMP": temp, "TEMP": temp})
        self.assertEqual(rc, 0, text)
        hits = [l for l in trace.splitlines() if "um_r3_" in l or l.rstrip().endswith("Drive Name: " + letter)]
        self.assertEqual(hits, [], "the temp folder path went through the session path API\n" + text)

    def test_R3A2_a_provider_qualified_relative_key_path_is_made_absolute(self):
        """r2 advisory A2 (pass on 61fad817): -KeyPath 'FileSystem::rel\\id' came back as the relative payload."""
        self._place(self.tmp / "rel" / "id_rel")
        for spelled in ("FileSystem::rel\\id_rel", "Microsoft.PowerShell.Core\\FileSystem::.\\rel\\id_rel"):
            with self.subTest(key_path=spelled):
                self._assert_chosen(self.tmp / "rel" / "id_rel", key_path=spelled)

    def test_R3A1_rooted_keys_still_resolve_on_both_hosts(self):
        """The string-only route still finds a rooted key, on PowerShell 7 and Windows PowerShell 5.1."""
        self._place(self.env_key)
        self._place(self.explicit_key)
        shells = [("pwsh", None)]
        winps = shutil.which("powershell")
        if winps:
            shells.append(("powershell 5.1", winps))
        dotted = str(self.tmp / "explicit dir" / ".." / "explicit dir" / "id_explicit")
        for label, shell in shells:
            with self.subTest(shell=label, case="env"):
                self._assert_chosen(self.env_key, shell=shell, env_key=self.env_key)
            with self.subTest(shell=label, case="dotted explicit"):
                self._assert_chosen(self.explicit_key, shell=shell, key_path=dotted)
            with self.subTest(shell=label, case="forward slashes"):
                self._assert_chosen(self.explicit_key, shell=shell, key_path=str(self.explicit_key).replace("\\", "/"))

    def test_R3P1A1_key_resolution_takes_no_drive_census(self):
        """r3 pass on d0b41456 A1: reading the session's drive table (Drive.GetAllForProvider) can enumerate the
        system drives and auto-mount a letter mapped after startup, a volume lookup before the bounded wait. The
        script must take no drive census at all: no Drive.* intrinsic and no Get-PSDrive.

        A source pin: a drive mapped after PowerShell starts, onto a stalled share, cannot be built in a test
        without changing the host's drive map.

        'PSDriveInfo' alone is let through: it is the type of an out parameter of the bounded session lookup (which
        names the provider of the one path asked about), not a listing. [System.IO.DriveInfo] is still refused."""
        code = [l.split("#", 1)[0] for l in UM_SSH.read_text(encoding="utf-8").splitlines()]
        offenders = [l.strip() for l in code
                     if ".Drive." in l or "Get-PSDrive" in l or "GetAllForProvider" in l
                     or "DriveInfo" in l.replace("PSDriveInfo", "")]
        self.assertEqual(offenders, [], "um-ssh.ps1 takes a drive census")

    def test_R3P1A1_a_drive_relative_key_on_the_current_drive_resolves_against_the_location(self):
        """With no drive census, a drive-relative key on the current drive (C:rel\\id) is still anchored to the
        PowerShell location, as the base Test-Path resolved it."""
        self._place(self.tmp / "rel" / "id_rel")
        letter = str(self.tmp)[0]
        self._assert_chosen(self.tmp / "rel" / "id_rel", key_path=letter + ":rel\\id_rel")

    def test_R3P2A1_path_normalization_runs_inside_the_bound(self):
        """r3 pass on f04f839c A1: the one-argument GetFullPath expands an 8.3 name ('ID_RSA~1') through
        GetLongPathNameW, which touches the disk, and it ran synchronously before the bounded wait. Every
        GetFullPath must run as a bounded task (bound through a MethodInfo, never called inline), and the temp
        folder (GetTempPath, which normalizes the same way) is computed only after the key is resolved.

        A source pin: a stalled SMB short-name lookup cannot be built in a test."""
        code = [l.split("#", 1)[0] for l in UM_SSH.read_text(encoding="utf-8").splitlines()]
        inline = [l.strip() for l in code if "GetFullPath(" in l or "GetPathRoot(" in l or "GetTempPath(" in l]
        self.assertEqual(inline, [], "path normalization called inline, outside the bounded wait")
        self.assertTrue(any("'GetFullPath'" in l for l in code), "GetFullPath is not bound as a task")
        resolve_only = next(i for i, l in enumerate(code) if l.strip().startswith("if ($ResolveKeyOnly)"))
        # HARDEN-1 (r4 pass on beeba7e6 A2): GetTempPath is bound as a task too, and only after the key.
        temp_lines = [i for i, l in enumerate(code) if "'GetTempPath'" in l or "$tempPathMethod)" in l]
        self.assertTrue(temp_lines and all(i > resolve_only for i in temp_lines), temp_lines)

    def test_R3P2A1_a_dotted_forward_slash_spelling_still_normalizes(self):
        """GetFullPath still normalizes inside the bound: '..' and '/' collapse in the printed path."""
        self._place(self.explicit_key)
        dotted = str(self.tmp).replace("\\", "/") + "/x/../explicit dir/id_explicit"
        self._assert_chosen(self.explicit_key, key_path=dotted)

    def test_R4_a_short_name_spelling_prints_the_long_path(self):
        """r4 (hosted CI shard 6/8, failures=38): the runner's TEMP is C:\\Users\\RUNNER~1\\..., and GetFullPath
        expands an 8.3 name, so the printed key is the long spelling of the same file. Pin that contract here
        instead of leaving it to whatever TEMP a host has."""
        self._place(self.explicit_key)
        self._place(self.env_key)
        short_explicit = _short_path(self.explicit_key)
        if str(short_explicit) == str(self.explicit_key):
            self.skipTest("8.3 short names are not generated on this volume")
        with self.subTest(case="-KeyPath"):
            self._assert_chosen(self.explicit_key, key_path=short_explicit)
        with self.subTest(case="MLV_UM_SSH_KEY"):
            self._assert_chosen(self.env_key, env_key=_short_path(self.env_key))

    def test_R4A3_a_provider_qualified_drive_relative_key_is_anchored_to_the_location(self):
        """r4 pass on beeba7e6 A3: 'FileSystem::C:rel\\id' came back from the session API as the drive-relative
        'C:rel\\id' and went straight to GetFullPath, which anchors it to the PROCESS directory, not the
        PowerShell location. The process directory here is <tmp>\\root; the location is <tmp>."""
        self._place(self.tmp / "rel" / "id_rel")
        letter = str(self.tmp)[0]
        for spelled in ("FileSystem::%s:rel\\id_rel" % letter,
                        "Microsoft.PowerShell.Core\\FileSystem::%s:rel\\id_rel" % letter):
            with self.subTest(key_path=spelled):
                inner = "Set-Location -LiteralPath '%s'; & '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath '%s'; exit $LASTEXITCODE" % (
                    str(self.tmp).replace("'", "''"), str(self.script).replace("'", "''"), spelled.replace("'", "''"))
                env = dict(os.environ, USERPROFILE=str(self.profile))
                env.pop("MLV_UM_SSH_KEY", None)
                result = _run_child([self.pwsh, "-NoProfile", "-NonInteractive", "-Command", UTF8_CHILD + inner],
                                    timeout=RUN_DEADLINE, env=env, cwd=str(self.root))
                text = result.stdout + result.stderr
                self.assertEqual(result.returncode, 0, text)
                self.assertEqual(result.stdout.strip(), str(self.tmp / "rel" / "id_rel"), text)

    # ---- UM-SSH-FLEET-KEY-FALLBACK-HARDEN-1 r1: the #968 OPEN list ----------------------------------------

    def _run_inner(self, inner, env_extra=None, cwd=None, shell=None):
        env = dict(os.environ, USERPROFILE=str(self.profile))
        env.pop("MLV_UM_SSH_KEY", None)
        env.update(env_extra or {})
        started = time.monotonic()
        result = _run_child([shell or self.pwsh, "-NoProfile", "-NonInteractive", "-Command", UTF8_CHILD + inner],
                            timeout=RUN_DEADLINE, env=env, cwd=str(cwd or self.tmp))
        return result.returncode, result.stdout.strip(), result.stdout + result.stderr, time.monotonic() - started

    def _hung_ssh(self):
        fake_ssh = self.tmp / "hung-ssh.cmd"
        fake_ssh.write_text("@ping -n 120 127.0.0.1 >nul\r\n", encoding="ascii")
        return fake_ssh

    def test_H1_home_relative_and_plain_relative_keys_never_reach_the_session_path_api(self):
        """r4 pass on beeba7e6 A1 (+ siblings): '~\\...' went through GetUnresolvedProviderPathFromPSPath, whose
        home expansion looks the home drive up (and auto-mounts a letter mapped after startup) before the bounded
        wait. A ~ path and a plain relative path are now resolved as strings from the current location."""
        cases = [
            ("explicit ~\\", ["-Command", "x", "-KeyPath", "~\\um_h1_tilde_marker\\id"], {}),
            ("env ~/", ["-Command", "x"], {"MLV_UM_SSH_KEY": "~/um_h1_envtilde_marker/id"}),
            ("explicit relative", ["-Command", "x", "-KeyPath", "rel\\um_h1_rel_marker"], {}),
            ("explicit dot-relative", ["-Command", "x", "-KeyPath", ".\\um_h1_dot_marker"], {}),
            ("explicit root-relative", ["-Command", "x", "-KeyPath", "\\um_h1_rootrel_marker\\id"], {}),
        ]
        for name, args, env_extra in cases:
            with self.subTest(case=name):
                rc, text, trace = self._traced(args + ["-ResolveKeyOnly", "-SshPath", "none.exe",
                                                       "-TimeoutSeconds", "30"], env_extra)
                self.assertEqual(rc, 1, text)
                hits = [l for l in trace.splitlines() if "um_h1_" in l]
                self.assertEqual(hits, [], "the session path API looked at the key path\n" + text)

    def test_H1_string_route_keeps_the_home_and_relative_answers(self):
        """The string route still finds what Test-Path found: ~ (both separators), relative, dot-relative, and a
        relative key under a named PSDrive location (anchored to the drive's folder, as Test-Path did)."""
        self._place(self.fleet_key)
        self._place(self.tmp / "rel" / "id_rel")
        self._assert_chosen(self.fleet_key, key_path="~/.ssh/id_ed25519_fleet")
        self._assert_chosen(self.fleet_key, key_path="~\\.ssh\\id_ed25519_fleet")
        self._assert_chosen(self.tmp / "rel" / "id_rel", key_path=".\\rel\\id_rel")
        alias = self.tmp / "alias"
        self._place(alias / "rel" / "id_rel")
        inner = ("Set-Location -LiteralPath '%s'; New-PSDrive -Name UmAlias -PSProvider FileSystem -Root '%s' | Out-Null; "
                 "Set-Location UmAlias:\\; & '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath 'rel\\id_rel'; "
                 "exit $LASTEXITCODE") % (str(self.tmp).replace("'", "''"), str(alias).replace("'", "''"),
                                          str(self.script).replace("'", "''"))
        rc, out, text, _ = self._run_inner(inner)
        self.assertEqual(rc, 0, text)
        self.assertEqual(out, str(alias / "rel" / "id_rel"), text)

    def test_H2_a_drive_relative_key_under_another_drive_location_is_never_misanchored(self):
        """r4 pass on 6334f3a9 A1 (+ siblings :85, :128): with the location on a named PSDrive (Temp:, here
        UmAlias:) whose folder is on C:, 'C:rel\\id' was anchored to that drive's folder, so a decoy there was
        chosen while Test-Path meant C:'s own location (here <tmp>, set before the PSDrive). Only the session knows
        C:'s location, so the session API answers it on a bounded worker: the real file wins, never the decoy."""
        letter = str(self.tmp)[0]
        real = self._place(self.tmp / "rel" / "id_rel")
        alias = self.tmp / "alias"
        decoy = self._place(alias / "rel" / "id_rel")
        for label, kp_arg, env_extra in (("-KeyPath", " -KeyPath '%s:rel\\id_rel'" % letter, {}),
                                         ("MLV_UM_SSH_KEY", "", {"MLV_UM_SSH_KEY": "%s:rel\\id_rel" % letter})):
            with self.subTest(case=label):
                inner = ("Set-Location -LiteralPath '%s'; New-PSDrive -Name UmAlias -PSProvider FileSystem -Root '%s' | Out-Null; "
                         "Set-Location UmAlias:\\; & '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe'%s; exit $LASTEXITCODE") % (
                    str(self.tmp).replace("'", "''"), str(alias).replace("'", "''"),
                    str(self.script).replace("'", "''"), kp_arg)
                rc, out, text, _ = self._run_inner(inner, env_extra)
                self.assertNotIn(str(decoy), out, "a drive-relative key was anchored to the PSDrive's folder\n" + text)
                self.assertEqual(rc, 0, text)
                self.assertEqual(out, str(real), text)

    def _under_alias(self, script_tail, sub="", env_extra=None):
        """Run um-ssh from a location on a FileSystem PSDrive UmAlias rooted at <tmp>\\alias (C: keeps <tmp>)."""
        alias = self.tmp / "alias"
        (alias / sub).mkdir(parents=True, exist_ok=True)
        inner = ("Set-Location -LiteralPath '%s'; New-PSDrive -Name UmAlias -PSProvider FileSystem -Root '%s' | Out-Null; "
                 "Set-Location 'UmAlias:\\%s'; & '%s' %s; exit $LASTEXITCODE") % (
            str(self.tmp).replace("'", "''"), str(alias).replace("'", "''"), sub,
            str(self.script).replace("'", "''"), script_tail)
        return self._run_inner(inner, env_extra)

    def test_H4_a_root_relative_key_is_anchored_to_the_psdrive_root(self):
        """HARDEN-1 pass on b0ceeff6 A1: '\\id' under UmAlias:\\sub (rooted at <tmp>\\alias) was anchored to the
        provider root (C:\\id); Test-Path anchored it to the PSDrive's root (<tmp>\\alias\\id)."""
        key = self._place(self.tmp / "alias" / "um_h4_id")
        rc, out, text, _ = self._under_alias("-Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath '\\um_h4_id'", sub="sub")
        self.assertEqual(rc, 0, text)
        self.assertEqual(out, str(key), text)

    def test_H4_a_drive_relative_receipt_keeps_its_set_content_meaning(self):
        """HARDEN-1 pass on b0ceeff6 A2: -ReceiptPath 'C:timeout.json' under a location on another drive was
        refused; Set-Content wrote it under C:'s own location. The bounded session lookup restores that."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        letter = str(self.tmp)[0]
        rc, out, text, _ = self._under_alias("-Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s:um-h4-receipt.json'" % (
            str(fake_ssh).replace("'", "''"), str(self.explicit_key).replace("'", "''"), letter))
        self.assertEqual(rc, 124, text)
        receipt = self.tmp / "um-h4-receipt.json"
        self.assertTrue(receipt.is_file(), text)
        self.assertIn('"outcome": "timeout"', receipt.read_text(encoding="ascii"))
        self.assertFalse((self.tmp / "alias" / "um-h4-receipt.json").exists(), text)

    def test_H4_a_late_receipt_open_leaves_no_handle_behind(self):
        """HARDEN-1 pass on b0ceeff6 A3: an open that finished after the 2 s grace left its FileStream undisposed,
        holding the receipt exclusively in a long-lived host. The writer now owns open..close, so once the late
        write lands the file can be opened exclusively and holds the full receipt."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        receipt = self.tmp / "um-h4-late.json"
        inner = ("& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s'; $rc = $LASTEXITCODE; "
                 "Start-Sleep -Seconds 4; "
                 "try { $fs = [System.IO.File]::Open('%s', 'Open', 'ReadWrite', 'None'); $fs.Dispose(); 'EXCLUSIVE-OK' } "
                 "catch { 'EXCLUSIVE-FAIL ' + $_.Exception.GetBaseException().Message }; exit $rc") % (
            str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"),
            str(self.explicit_key).replace("'", "''"), str(receipt).replace("'", "''"), str(receipt).replace("'", "''"))
        rc, out, text, _ = self._run_inner(inner, {"MLV_UM_SSH_TEST_STALL": "receipt=3000"})
        self.assertEqual(rc, 124, text)
        self.assertIn("timeout receipt not written within 2 s", text)
        self.assertIn("EXCLUSIVE-OK", text)
        self.assertIn('"outcome": "timeout"', receipt.read_text(encoding="ascii"))

    def test_H5_a_receipt_path_with_percent_sequences_names_exactly_that_file(self):
        """HARDEN-1 pass on 5319e7aa A1: [Uri]$path unescaped 'receipt%41.json' to receiptA.json and a literal
        '%2e%2e' folder to '..', so the receipt went to a different file. Set-Content kept them literal."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        odd_dir = self.tmp / "nest" / "%2e%2e"   # nested: a '..' misreading lands at <tmp>\receipt.json, inside this test
        odd_dir.mkdir(parents=True)
        shells = [("pwsh", None)]
        winps = shutil.which("powershell")
        if winps:
            shells.append(("powershell 5.1", winps))
        for label, shell in shells:
            for name, receipt in (("percent file", self.tmp / "receipt%41.json"),
                                  ("percent dir", odd_dir / "receipt.json"),
                                  ("hash and space", self.tmp / "re #ceipt.json")):
                with self.subTest(shell=label, case=name):
                    inner = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s'; exit $LASTEXITCODE" % (
                        str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"),
                        str(self.explicit_key).replace("'", "''"), str(receipt).replace("'", "''"))
                    rc, out, text, _ = self._run_inner(inner, shell=shell)
                    self.assertEqual(rc, 124, text)
                    self.assertTrue(receipt.is_file(), "receipt not at the literal path\n" + text)
                    self.assertIn('"outcome"', receipt.read_text(encoding="ascii"), self._receipt_seen(receipt, rc, text))
                    receipt.unlink()
                    self.assertFalse((self.tmp / "receiptA.json").exists(), text)
                    self.assertFalse((self.tmp / "receipt.json").exists(), text)

    def _file_uri_local_paths(self, spellings, shell=None, culture=None):
        """Feed each spelling to the script's own ConvertTo-UmSshFileUri (extracted by AST, so the real function
        runs, not a copy) and return the System.Uri LocalPath of each result, or 'THROW'. With culture, the
        conversion runs under that CurrentCulture (r5 pass on f88cd18d A3: tr-TR)."""
        inner = (("[System.Globalization.CultureInfo]::CurrentCulture = '%s'; " % culture if culture else "") +
                 "$ast = [System.Management.Automation.Language.Parser]::ParseFile('%s', [ref]$null, [ref]$null); "
                 "$fn = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -eq 'ConvertTo-UmSshFileUri' }, $true); "
                 ". ([scriptblock]::Create($fn.Extent.Text)); "
                 "foreach ($p in ($env:UM_H6_PATHS -split '\\|')) { try { ([Uri](ConvertTo-UmSshFileUri $p)).LocalPath } catch { 'THROW' } }") % (
            str(self.script).replace("'", "''"))
        rc, out, text, _ = self._run_inner(inner, {"UM_H6_PATHS": "|".join(spellings)}, shell=shell)
        self.assertEqual(rc, 0, text)
        lines = out.splitlines()
        self.assertEqual(len(lines), len(spellings), text)
        return lines

    def test_H6_extended_receipt_paths_keep_their_filesystem_destination(self):
        """HARDEN-1 pass on 7855d436 A1: '\\\\?\\C:\\x' and '\\\\?\\UNC\\srv\\share\\x' were read as a UNC host '?', so the
        file: URI's LocalPath was '/' and the receipt was silently never written. Differential: generated spellings
        (plain, \\\\?\\, \\\\.\\, \\\\?\\UNC\\ in both cases, '/' separators) against an exact oracle built from the
        components, with literal '%41', '%2e%2e', '#', space, '+', '&' in the names."""
        import random
        rnd = random.Random(20261203)
        names = ["a", "re%41", "%2e%2e", "re #x", "dir b", "x+y", "a&b", "n.json", "%", "100%25"]
        spellings, expected = [], []
        for _ in range(60):
            segs = [rnd.choice(names) for _ in range(rnd.randint(1, 4))]
            if rnd.random() < 0.5:
                drive = rnd.choice("CDz")
                prefix = rnd.choice(["", "\\\\?\\", "\\\\.\\"])
                spelled = prefix + drive + ":\\" + "\\".join(segs)
                want = drive + ":\\" + "\\".join(segs)
            else:
                prefix = rnd.choice(["\\\\", "\\\\?\\UNC\\", "\\\\.\\UNC\\", "\\\\?\\unc\\"])
                spelled = prefix + "srv\\share\\" + "\\".join(segs)
                want = "\\\\srv\\share\\" + "\\".join(segs)
            if rnd.random() < 0.3:
                spelled = spelled.replace("\\", "/")
            spellings.append(spelled)
            expected.append(want)
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            got = self._file_uri_local_paths(spellings, shell=shell)
            for spelled, want, have in zip(spellings, expected, got):
                with self.subTest(shell=label, path=spelled):
                    self.assertEqual(have, want)

    def test_H6_an_extended_drive_receipt_is_written_where_it_was_asked(self):
        """End to end: -ReceiptPath '\\\\?\\<tmp>\\receipt.json' lands at that file, and '\\\\.\\' likewise."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        for prefix in ("\\\\?\\", "\\\\.\\"):
            receipt = self.tmp / ("um-h6-%s.json" % ("q" if "?" in prefix else "dot"))
            with self.subTest(prefix=prefix):
                inner = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s'; exit $LASTEXITCODE" % (
                    str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"),
                    str(self.explicit_key).replace("'", "''"), (prefix + str(receipt)).replace("'", "''"))
                rc, out, text, _ = self._run_inner(inner)
                self.assertEqual(rc, 124, text)
                self.assertTrue(receipt.is_file(), "extended-path receipt was not written\n" + text)
                self.assertIn('"outcome": "timeout"', receipt.read_text(encoding="ascii"))

    def test_H6_a_device_path_with_no_file_form_says_so_instead_of_dropping_the_receipt(self):
        """A \\\\?\\Volume{...} path has no file: URI form. It must be refused on stderr (exit stays 124), never
        silently omitted: the same class as the extended-drive loss, one spelling over."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        inner = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s'; exit $LASTEXITCODE" % (
            str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"),
            str(self.explicit_key).replace("'", "''"), "\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\receipt.json")
        rc, out, text, _ = self._run_inner(inner)
        self.assertEqual(rc, 124, text)
        self.assertIn("timeout receipt not written", text)

    def test_H6_extended_paths_with_literal_dot_space_or_device_segments_are_refused(self):
        """Adversary r2 pass on 1920987d A3: '\\\\?\\' turns Win32 normalization off, so 'tools.', '..', '.', a
        trailing space and NUL are literal names there; stripping the prefix made them normalize to another file.
        Such a spelling is refused (never rewritten). The '\\\\.\\' device prefix is normalized by Win32, so it is
        still converted."""
        refused = ["\\\\?\\C:\\a\\tools.\\r.json", "\\\\?\\C:\\a\\..\\r.json", "\\\\?\\C:\\a\\.\\r.json",
                   "\\\\?\\C:\\a\\b \\r.json", "\\\\?\\C:\\a\\nul.json", "\\\\?\\C:\\a\\CON\\r.json",
                   "\\\\?\\C:\\a\\\\r.json", "\\\\?\\UNC\\srv\\share\\x.\\r.json", "\\\\?\\C:\\a\\r.json.",
                   "\\\\?\\C:\\a\\com1.txt", "\\\\?\\C:\\a/b\\r.json",
                   # pass on 443781c4 A2: the superscript digits are device names too (COM1-COM3, LPT1-LPT3 sup)
                   "\\\\?\\C:\\a\\COM\u00b9.txt", "\\\\?\\C:\\a\\com\u00b2", "\\\\?\\C:\\a\\LPT\u00b3.json",
                   "\\\\?\\C:\\a\\lpt\u00b9"]
        converted = {"\\\\.\\C:\\a\\tools.\\r.json": "C:\\a\\tools.\\r.json",
                     "\\\\?\\C:\\a\\tools.x\\r.json": "C:\\a\\tools.x\\r.json",
                     "\\\\?\\C:\\a\\console\\r.json": "C:\\a\\console\\r.json"}
        got = self._file_uri_local_paths(refused + list(converted))
        for spelled, have in zip(refused, got):
            with self.subTest(path=spelled):
                self.assertEqual(have, "THROW")
        for (spelled, want), have in zip(converted.items(), got[len(refused):]):
            with self.subTest(path=spelled):
                self.assertEqual(have, want)
        # End to end: the existing 'sub' folder must not receive the receipt meant for the literal 'sub.' one.
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        (self.tmp / "sub").mkdir()
        inner = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s'; exit $LASTEXITCODE" % (
            str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"),
            str(self.explicit_key).replace("'", "''"), ("\\\\?\\" + str(self.tmp) + "\\sub.\\r.json").replace("'", "''"))
        rc, out, text, _ = self._run_inner(inner)
        self.assertEqual(rc, 124, text)
        self.assertIn("timeout receipt not written", text)
        self.assertFalse((self.tmp / "sub" / "r.json").exists(), "the receipt landed in the normalized folder\n" + text)

    def test_H7_a_relative_key_cannot_leave_the_psdrive_root_it_is_anchored_to(self):
        """Adversary r2 pass on 1920987d A1: under a PSDrive rooted below its volume (UmAlias: = <tmp>\\alias), a
        string-joined '..\\x' reached <tmp>\\x, which Test-Path refused. Inside the root '..' still works."""
        outside = self._place(self.tmp / "um_h7_outside")
        inside = self._place(self.tmp / "alias" / "um_h7_inside")
        for label, key_path, sub, want_rc in (("dot-dot above root", "..\\um_h7_outside", "", 1),
                                              ("dot-dot above root from sub", "..\\..\\um_h7_outside", "sub", 1),
                                              ("root-relative dot-dot", "\\..\\um_h7_outside", "sub", 1),
                                              ("dot-dot inside root", "sub\\..\\um_h7_inside", "", 0),
                                              ("dot-dot from sub inside root", "..\\um_h7_inside", "sub", 0)):
            with self.subTest(case=label):
                rc, out, text, _ = self._under_alias("-Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath '%s'" % key_path, sub=sub)
                self.assertEqual(rc, want_rc, text)
                self.assertNotEqual(out, str(outside), "the key escaped the PSDrive root\n" + text)
                if want_rc == 0:
                    self.assertEqual(out, str(inside), text)

    def test_H7_provider_qualified_and_psdrive_paths_are_looked_up_on_the_bounded_worker(self):
        """Adversary r2 pass on 1920987d A2: 'FileSystem::<path>' and 'UmAlias:\\x' ran the synchronous session
        lookup in line, before the bounded wait, for keys and receipts alike. With the lookup stalled (the
        session-path seam) the call now ends by its bound: the receipt says so, the key ends the call at 124."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        stall = {"MLV_UM_SSH_TEST_STALL": "session-path=60000"}
        receipt = self.tmp / "um-h7-receipt.json"
        inner = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath 'FileSystem::%s'; exit $LASTEXITCODE" % (
            str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"),
            str(self.explicit_key).replace("'", "''"), str(receipt).replace("'", "''"))
        rc, out, text, elapsed = self._run_inner(inner, stall)
        self.assertEqual(rc, 124, text)
        self.assertIn("timeout receipt not written within 2 s", text)
        self.assertLess(elapsed, 2 + 2 + 20, text)
        inner = "& '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -TimeoutSeconds 2 -KeyPath 'FileSystem::%s'; exit $LASTEXITCODE" % (
            str(self.script).replace("'", "''"), str(self.explicit_key).replace("'", "''"))
        rc, out, text, elapsed = self._run_inner(inner, stall)
        self.assertEqual(rc, 124, text)
        self.assertIn("resolving the private key", text)
        self.assertLess(elapsed, 2 + 20, text)
        with self.subTest(case="controls: no stall, both spellings still resolve and write"):
            rc, out, text, _ = self._run_inner(inner)
            self.assertEqual((rc, out), (0, str(self.explicit_key)), text)
            rc, out, text, _ = self._under_alias(
                "-Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath 'UmAlias:\\um-h7-alias.json'" % (
                    str(fake_ssh).replace("'", "''"), str(self.explicit_key).replace("'", "''")))
            self.assertEqual(rc, 124, text)
            self.assertIn('"outcome": "timeout"', (self.tmp / "alias" / "um-h7-alias.json").read_text(encoding="ascii"))

    def test_H7_a_non_filesystem_provider_path_is_never_a_key_or_a_receipt(self):
        """Adversary r2 pass on 443781c4 A1: 'Environment::<file path>' came back from the session lookup as a
        rooted path and was taken for a file. Only 'FileSystem::' (or the module-qualified spelling) names the
        file system; any other provider-qualified spelling is not a path. The FileSystem:: one still resolves."""
        key = self._place(self.tmp / "um_h7_provider_key")
        for label, spelled in (("Environment::", "Environment::" + str(key)),
                               ("Registry::", "Registry::" + str(key)),
                               ("Function::", "Function::" + str(key))):
            with self.subTest(case=label):
                inner = "& '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath '%s'; exit $LASTEXITCODE" % (
                    str(self.script).replace("'", "''"), spelled.replace("'", "''"))
                rc, out, text, _ = self._run_inner(inner)
                self.assertEqual(rc, 1, text)
                self.assertNotIn(str(key), out, text)
        for spelled in ("FileSystem::" + str(key), "Microsoft.PowerShell.Core\\FileSystem::" + str(key)):
            with self.subTest(case="control " + spelled.split("::")[0]):
                inner = "& '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath '%s'; exit $LASTEXITCODE" % (
                    str(self.script).replace("'", "''"), spelled.replace("'", "''"))
                rc, out, text, _ = self._run_inner(inner)
                self.assertEqual((rc, out), (0, str(key)), text)

    def test_H4_a_non_ascii_digit_in_the_stall_seam_is_ignored(self):
        """HARDEN-1 pass on b0ceeff6 A4: \\d matched U+0661 and the [int] cast then threw before resolution."""
        self._place(self.explicit_key)
        inner = "$ErrorActionPreference = 'Stop'; & '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath '%s'; exit $LASTEXITCODE" % (
            str(self.script).replace("'", "''"), str(self.explicit_key).replace("'", "''"))
        rc, out, text, _ = self._run_inner(inner, {"MLV_UM_SSH_TEST_STALL": "receipt=\u0661"})
        self.assertEqual(rc, 0, text)
        self.assertEqual(out, str(self.explicit_key), text)

    def test_H4_a_stalled_session_lookup_ends_by_the_bound(self):
        """The bounded session lookup (drive-relative key under another drive's location) is held by the seam as
        a stalled auto-mount would be: the call ends at the bound with exit 124."""
        letter = str(self.tmp)[0]
        rc, out, text, elapsed = self._under_alias(
            "-Command x -ResolveKeyOnly -SshPath 'none.exe' -TimeoutSeconds 2 -KeyPath '%s:rel\\id_rel'" % letter,
            env_extra={"MLV_UM_SSH_TEST_STALL": "session-path=60000"})
        self.assertEqual(rc, 124, text)
        self.assertIn("resolving the private key", text)
        self.assertLess(elapsed, 2 + 20, text)

    def test_H3_control_the_stall_seam_bites_in_key_resolution(self):
        """Control for the stall rows: MLV_UM_SSH_TEST_STALL holds the bounded normalize wait, as a stalled share
        would, and the call ends at the bound with exit 124. Without it the stall rows below could pass vacuously."""
        self._place(self.explicit_key)
        env = {"MLV_UM_SSH_TEST_STALL": "normalize=60000"}
        inner = "& '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -TimeoutSeconds 2 -KeyPath '%s'; exit $LASTEXITCODE" % (
            str(self.script).replace("'", "''"), str(self.explicit_key).replace("'", "''"))
        rc, out, text, elapsed = self._run_inner(inner, env)
        self.assertEqual(rc, 124, text)
        self.assertIn("resolving the private key", text)
        self.assertLess(elapsed, 2 + 20, text)

    def test_H3_a_stalled_temp_folder_ends_the_call_at_the_bound(self):
        """r4 pass on beeba7e6 A2 / advisory A2 (sibling :103): GetTempPath and the known_hosts folder creation ran
        inline before the next deadline check, so a TEMP on a stalled share held the call past -TimeoutSeconds.
        Each is a bounded task now: the stall ends the call with exit 124 and no ssh process is started."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        for stage, where in (("temp-path", "reading the temp folder"), ("temp-dir", "creating ")):
            with self.subTest(stage=stage):
                inner = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s'; exit $LASTEXITCODE" % (
                    str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"),
                    str(self.explicit_key).replace("'", "''"))
                rc, out, text, elapsed = self._run_inner(inner, {"MLV_UM_SSH_TEST_STALL": stage + "=60000"})
                self.assertEqual(rc, 124, text)
                self.assertIn("no ssh process was started", text)
                self.assertIn(where, text)
                self.assertLess(elapsed, 2 + 20, text)

    def test_H3_a_stalled_receipt_write_cannot_hold_exit_124(self):
        """r2 pass on 56023fc1 advisory A2 (= r3 A3, r4 advisory A2): after an ssh timeout the receipt Set-Content
        ran with no deadline, so a stalled receipt share delayed exit 124. It gets a 2 s grace now and says so."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        receipt = self.tmp / "receipt.json"
        inner = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s'; exit $LASTEXITCODE" % (
            str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"),
            str(self.explicit_key).replace("'", "''"), str(receipt).replace("'", "''"))
        rc, out, text, elapsed = self._run_inner(inner, {"MLV_UM_SSH_TEST_STALL": "receipt=60000"})
        self.assertEqual(rc, 124, text)
        self.assertIn("timeout receipt not written within 2 s", text)
        # Adversary pass on 2cb846d9 A3: the write is abandoned, not cancelled, so the note never claims it cannot land.
        self.assertIn("a late write may still land", text)
        self.assertLess(elapsed, 2 + 2 + 20, text)
        # The seam stalls the wait, not the open, so the file itself may exist; the call did not wait for it.
        receipt.unlink(missing_ok=True)
        with self.subTest(case="no stall: the receipt is still written"):
            rc, out, text, elapsed = self._run_inner(inner)
            self.assertEqual(rc, 124, text)
            self.assertTrue(receipt.is_file(), text)
            self.assertIn('"outcome": "timeout"', receipt.read_text(encoding="ascii"))

    def test_R9_A3_an_abandoned_receipt_writer_never_replaces_a_newer_receipt(self):
        """Adversary pass on 2cb846d9 A3 (open half): in a long-lived host, call 1's abandoned writer finished its open
        after call 2 had written and, opening with FileMode.Create, replaced the newer receipt. The seam receipt-open=8000
        holds call 1's open on the worker past the grace and past call 2's write. The writer writes a new file of its own
        and claims the receipt name atomically before it renames that file; the timed-out call marks it abandoned first,
        so the late writer changes nothing and call 2's receipt (timeoutSeconds 3) stands. The note says the abandoned
        write will not land."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        receipt = self.tmp / "um-r9-a3.json"
        call = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds %%d -KeyPath '%s' -ReceiptPath '%s'" % (
            str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"),
            str(self.explicit_key).replace("'", "''"), str(receipt).replace("'", "''"))
        inner = ("$env:MLV_UM_SSH_TEST_STALL = 'receipt-open=8000'; " + (call % 2) + "; $rc1 = $LASTEXITCODE; "
                 "$env:MLV_UM_SSH_TEST_STALL = $null; " + (call % 3) + "; $rc2 = $LASTEXITCODE; "
                 "Start-Sleep -Seconds 8; "
                 "try { $fs = [System.IO.File]::Open('%s', 'Open', 'ReadWrite', 'None'); $fs.Dispose(); 'EXCLUSIVE-OK' } "
                 "catch { 'EXCLUSIVE-FAIL ' + $_.Exception.GetBaseException().Message }; "
                 "'RC|' + $rc1 + '|' + $rc2; exit 0") % str(receipt).replace("'", "''")
        rc, out, text, elapsed = self._run_inner(inner)
        self.assertIn("RC|124|124", text)
        self.assertIn("timeout receipt not written within 2 s", text, "call 1's open was not held past the grace\n" + text)
        self.assertIn("abandoned before it replaced the file", text)
        self.assertNotIn("a late write may still land", text, "call 1 claimed a late write may land, but it was abandoned\n" + text)
        self.assertIn("EXCLUSIVE-OK", text)
        self.assertIn('"timeoutSeconds": 3', receipt.read_text(encoding="ascii"),
                      "the abandoned writer of call 1 replaced call 2's newer receipt\n" + text)

    # The A3 writer on its own: generated interleavings of the write and the abandon against an exact oracle. abandon
    # answers 0 (it won: the file keeps its old bytes and the write reports 2) or 1 (the write had claimed: the file holds
    # the new bytes and the write reports 1). Nothing else is allowed, at any interleaving.
    WRITER_HARNESS = r"""
param([string]$Script, [string]$Work)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Script, [ref]$null, [ref]$null)
foreach ($name in @('Get-UmSshNative', 'New-UmSshReceiptJob')) {
    $fn = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq $name }, $true)
    if (-not $fn) { 'MISSING ' + $name; exit 3 }
    . ([scriptblock]::Create($fn.Extent.Text))
}
foreach ($v in @('casMethod', 'umSshNative')) {
    $as = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.AssignmentStatementAst] -and
        $a.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and $a.Left.VariablePath.UserPath -ceq $v }, $true)
    if (-not $as) { 'MISSING $' + $v; exit 3 }
    . ([scriptblock]::Create($as.Extent.Text))
}
$f = Join-Path $Work 'um-r9-writer.json'
$ascii = [System.Text.Encoding]::ASCII
$rng = [System.Random]::new(986)
for ($i = 0; $i -lt 300; $i++) {
    [System.IO.File]::WriteAllBytes($f, $ascii.GetBytes('OLD'))
    $job = New-UmSshReceiptJob $f $ascii.GetBytes('NEW' + $i) 0
    $mode = $i % 3
    if ($mode -eq 0) {
        $ab = $job.Abandon.Invoke(); $t = [System.Threading.Tasks.Task]::Run($job.Write)
    } else {
        $t = [System.Threading.Tasks.Task]::Run($job.Write)
        [System.Threading.Thread]::SpinWait($(if ($mode -eq 1) { $rng.Next(0, 20000) } else { $rng.Next(0, 2000000) }))
        $ab = $job.Abandon.Invoke()
    }
    [void]$t.Wait(30000)
    'P|{0}|{1}|{2}|{3}|{4}' -f $i, $mode, $ab, $t.Result, $ascii.GetString([System.IO.File]::ReadAllBytes($f))
}
# A late open: the abandoned writer opens only after a newer receipt was written.
[System.IO.File]::WriteAllBytes($f, $ascii.GetBytes('OLD'))
$late = New-UmSshReceiptJob $f $ascii.GetBytes('LATE') 1500
$lt = [System.Threading.Tasks.Task]::Run($late.Write)
$lab = $late.Abandon.Invoke()
$newer = New-UmSshReceiptJob $f $ascii.GetBytes('NEWER') 0
$nt = [System.Threading.Tasks.Task]::Run($newer.Write)
[void]$nt.Wait(30000); [void]$lt.Wait(30000)
'L|{0}|{1}|{2}|{3}' -f $lab, $lt.Result, $nt.Result, $ascii.GetString([System.IO.File]::ReadAllBytes($f))
'END'
"""

    def test_R9_A3_receipt_writer_claim_is_exact_at_every_interleaving(self):
        """Adversary pass on 2cb846d9 A3: the writer and the abandon race on one atomic claim (Interlocked.CompareExchange
        after the open, before the truncate). 300 generated interleavings (abandon first; abandon after a short or a long
        random spin) per shell, each checked against the exact oracle above, plus the late-open case of the finding."""
        harness = self.tmp / "um-r9-writer-harness.ps1"
        harness.write_text(self.WRITER_HARNESS, encoding="ascii")
        work = self.tmp / "writer-work"
        work.mkdir(exist_ok=True)
        shells = [("pwsh", self.pwsh)]
        if shutil.which("powershell"):
            shells.append(("powershell 5.1", shutil.which("powershell")))
        for label, shell in shells:
            with self.subTest(shell=label):
                result = _run_child([shell, "-NoProfile", "-NonInteractive", "-File", self._utf8_file(harness),
                                     "-Script", str(UM_SSH), "-Work", str(work)], timeout=600, cwd=str(self.tmp))
                lines = result.stdout.splitlines()
                text = result.stdout[-3000:] + result.stderr[-3000:]
                self.assertEqual(result.returncode, 0, text)
                self.assertTrue(lines and lines[-1] == "END", text)
                rows = [l.split("|") for l in lines if l.startswith("P|")]
                self.assertEqual(len(rows), 300, text)
                bad = []
                for _, i, mode, ab, res, got in rows:
                    want = ("0", "2", "OLD") if ab == "0" else ("1", "1", "NEW" + i)
                    if (ab, res, got) != want or (mode == "0" and ab != "0"):
                        bad.append((i, mode, ab, res, got))
                self.assertEqual(bad[:10], [], "%s: %d of 300 interleavings disagree with the oracle" % (label, len(bad)))
                self.assertIn("L|0|2|1|NEWER", lines, "the late open replaced the newer receipt\n" + text)
        # RED side: each mutant breaks the protocol in one place and must be seen, so the check is not vacuous.
        source = UM_SSH.read_text(encoding="ascii")
        for name, old, new in (("the writer truncates the receipt itself (CREATE_ALWAYS on its name)",
                                "@($stageName, $X::Constant(0x40010000), $X::Constant(0),\n        $X::Constant([IntPtr]::Zero), $X::Constant(1)",
                                "@($receiptName, $X::Constant(0x40010000), $X::Constant(0),\n        $X::Constant([IntPtr]::Zero), $X::Constant(2)"),
                               ("the write ignores the claim", "$X::IfThen($claim, $inPlace)", "$inPlace"),
                               ("the abandon never wins", "$X::Constant(2), $X::Constant(0)", "$X::Constant(2), $X::Constant(5)")):
            with self.subTest(mutant=name):
                self.assertEqual(source.count(old), 1, "mutant site moved: " + old)
                mutant = self.tmp / ("um-ssh-writer-mutant-%d.ps1" % len(list(self.tmp.glob("um-ssh-writer-mutant-*.ps1"))))
                mutant.write_text(source.replace(old, new), encoding="ascii")
                result = _run_child([self.pwsh, "-NoProfile", "-NonInteractive", "-File", self._utf8_file(harness),
                                     "-Script", str(mutant), "-Work", str(work)], timeout=600, cwd=str(self.tmp))
                lines = result.stdout.splitlines()
                rows = [l.split("|") for l in lines if l.startswith("P|")]
                seen = (result.returncode != 0 or "L|0|2|1|NEWER" not in lines or
                        any((ab, res, got) != (("0", "2", "OLD") if ab == "0" else ("1", "1", "NEW" + i)) or (mode == "0" and ab != "0")
                            for _, i, mode, ab, res, got in rows))
                self.assertTrue(seen, "the writer check did not see the mutant '%s'" % name)

    def _receipt_inner(self, receipt, bound):
        return "& '%s' -Command x -SshPath '%s' -TimeoutSeconds %d -KeyPath '%s' -ReceiptPath '%s'; exit $LASTEXITCODE" % (
            str(self.script).replace("'", "''"), str(self._hung_ssh()).replace("'", "''"), bound,
            str(self.explicit_key).replace("'", "''"), str(receipt).replace("'", "''"))

    def test_R4_a_slow_cold_start_of_the_receipt_writer_does_not_eat_the_grace(self):
        """r3 finding (hosted CI heavy 9/23: 'bound: no timeout receipt was written'): the receipt writer's one-time
        cold-start cost ran INSIDE the 2 s post-budget grace, so on a loaded host it could use the whole grace and the
        receipt was never written. The cold start is paid while ssh runs now. The seam receipt-cold=2500 stands in
        for a cold start longer than the grace; with it the receipt must still land, with no stall note."""
        self._place(self.explicit_key)
        receipt = self.tmp / "um-r4-cold.json"
        rc, out, text, elapsed = self._run_inner(self._receipt_inner(receipt, 6), {"MLV_UM_SSH_TEST_STALL": "receipt-cold=2500"})
        self.assertEqual(rc, 124, text)
        self.assertNotIn("timeout receipt not written", text)
        self.assertTrue(receipt.is_file(), "the cold start was charged to the grace and the receipt was lost\n" + text)
        self.assertIn('"outcome": "timeout"', receipt.read_text(encoding="ascii"))

    def test_R4_a_slow_cold_start_never_outlasts_the_wall_clock_bound(self):
        """Adversary pass on d6654262 A1: the cold start ran after ssh was started and its seam delay was not bounded, so
        receipt-cold=60000 left ssh unsupervised for 60 s under a 2 s bound. It runs before ssh now, under the bound:
        the call ends by it (exit 124, no ssh started) however long the cold start is."""
        self._place(self.explicit_key)
        receipt = self.tmp / "um-r4-cold-bound.json"
        rc, out, text, elapsed = self._run_inner(self._receipt_inner(receipt, 2), {"MLV_UM_SSH_TEST_STALL": "receipt-cold=60000"})
        self.assertEqual(rc, 124, text)
        self.assertIn("no ssh process was started", text)
        self.assertLess(elapsed, 2 + 20, "the cold start held the call past its bound (%.1f s)\n%s" % (elapsed, text))

    def test_R4_a_psdrive_spelling_of_a_non_filesystem_provider_is_never_a_key_or_a_receipt(self):
        """Adversary pass on d6654262 A2: 'Env:C:\\Windows\\win.ini' came back from the session lookup as the rooted
        item name 'C:\\Windows\\win.ini' and was taken for that file (the base refused any non-FileSystem provider).
        Env:, Variable:, Function: and Alias: spellings of an existing file are not paths; a FileSystem PSDrive
        spelling still resolves."""
        key = self._place(self.tmp / "um_r4_psdrive_key")
        for drive in ("Env", "Variable", "Function", "Alias"):
            with self.subTest(case=drive + ": key"):
                inner = "& '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath '%s:%s'; exit $LASTEXITCODE" % (
                    str(self.script).replace("'", "''"), drive, str(key).replace("'", "''"))
                rc, out, text, _ = self._run_inner(inner)
                self.assertEqual(rc, 1, text)
                self.assertNotIn(str(key), out, text)
        self._place(self.explicit_key)
        for drive in ("Env", "Variable"):
            with self.subTest(case=drive + ": receipt"):
                receipt = self.tmp / ("um-r4-%s-receipt.json" % drive)
                inner = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s:%s'; exit $LASTEXITCODE" % (
                    str(self.script).replace("'", "''"), str(self._hung_ssh()).replace("'", "''"),
                    str(self.explicit_key).replace("'", "''"), drive, str(receipt).replace("'", "''"))
                rc, out, text, _ = self._run_inner(inner)
                self.assertEqual(rc, 124, text)
                self.assertIn("not a filesystem path", text)
                self.assertFalse(receipt.exists(), text)
        with self.subTest(case="control: a FileSystem PSDrive spelling still resolves"):
            alias_key = self._place(self.tmp / "alias" / "um_r4_alias_key")
            rc, out, text, _ = self._under_alias("-Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath 'UmAlias:\\um_r4_alias_key'")
            self.assertEqual((rc, out), (0, str(alias_key)), text)

    def test_R11_a_non_filesystem_drive_is_refused_however_its_path_is_spelled(self):
        """Key review on 00ddae27: 'Env:.\\C:\\Windows\\win.ini' was accepted. The session folds the leading '.\\', so
        its answer no longer equalled the text after 'Env:' and was taken for a file. Grid over drives x the spellings
        between 'Name:' and the path, on both engines, against the exact rule: a key iff the drive's provider is
        FileSystem. Q: is a caller-made single-letter drive, which takes the drive-relative route."""
        key = self._place(self.tmp / "um_r11_key")
        leads = ["", ".\\", "./", "..\\", "../", ".\\.\\", "..\\..\\", "\\", "\\\\", "/", "\\.\\"]
        refused = ["Env", "Variable", "Function", "Alias", "HKLM", "HKCU", "Cert", "WSMan", "UmEnv", "Q"]
        spellings = [drive + ":" + lead + str(key) for drive in refused for lead in leads]
        fs_key = self._place(self.tmp / "alias" / "um_r11_alias_key")
        accepted = ["UmAlias:" + lead + "um_r11_alias_key" for lead in ("", "\\", ".\\", "./")]
        listing = self.tmp / "um-r11-spellings.txt"
        listing.write_text("".join(s + "\n" for s in spellings + accepted), encoding="ascii")
        quote = lambda p: str(p).replace("'", "''")
        inner = ("New-PSDrive -Name UmEnv -PSProvider Environment -Root '' | Out-Null; "
                 "New-PSDrive -Name Q -PSProvider Environment -Root '' | Out-Null; "
                 "New-PSDrive -Name UmAlias -PSProvider FileSystem -Root '%s' | Out-Null; "
                 "foreach ($k in [System.IO.File]::ReadAllLines('%s')) { "
                 "$o = & '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath $k; "
                 "'R|{0}|{1}|{2}' -f $k, $LASTEXITCODE, $o }; 'END'; exit 0") % (
            quote(self.tmp / "alias"), quote(listing), quote(self.script))
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            with self.subTest(shell=label):
                rc, out, text, _ = self._run_inner(inner, shell=shell)
                lines = out.splitlines()
                self.assertEqual((rc, lines[-1:]), (0, ["END"]), text[-3000:])
                got = {p[1]: (p[2], p[3]) for p in (l.split("|") for l in lines if l.startswith("R|"))}
                want = {s: ("1", "") for s in spellings}
                want.update({s: ("0", str(fs_key)) for s in accepted})
                bad = [(s, want[s], got.get(s)) for s in want if got.get(s) != want[s]]
                self.assertEqual(bad[:12], [], "%d of %d spellings disagree" % (len(bad), len(want)))

    def test_R11_a_dot_spelled_non_filesystem_drive_is_never_a_receipt(self):
        """The receipt destination takes the same resolution as the key, so the same spelling must write nothing."""
        self._place(self.explicit_key)
        for drive, lead in (("Env", ".\\"), ("Variable", "..\\")):
            with self.subTest(case=drive + ":" + lead):
                receipt = self.tmp / ("um-r11-%s-receipt.json" % drive)
                rc, out, text, _ = self._run_inner(self._receipt_inner(drive + ":" + lead + str(receipt), 2))
                self.assertEqual(rc, 124, text)
                self.assertIn("not a filesystem path", text)
                self.assertFalse(receipt.exists(), text)

    def test_R4_extended_paths_refuse_exactly_the_reserved_device_names(self):
        """Adversary pass on d6654262 A3/A4: the device test matched COM0 and LPT0 (ordinary names) and missed a space
        before the dot or stream colon ('NUL .txt', 'COM1 :s'), which Win32 still treats as the device. Differential
        over generated segments against an exact oracle: refused iff the stem (up to the first '.' or ':', trailing
        spaces dropped) is CON, PRN, AUX, NUL, COM1-9, LPT1-9 (superscript 1-3 too), CONIN$ or CONOUT$, or the
        segment ends in a dot or a space."""
        import itertools
        reserved = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}
        reserved |= {"%s%s" % (p, d) for p in ("COM", "LPT") for d in "123456789\u00b9\u00b2\u00b3"}
        stems = ["con", "NUL", "Prn", "aux", "COM0", "com1", "COM9", "LPT0", "lpt5", "Lpt\u00b3", "COM\u00b9", "COM", "LPT",
                 "CONIN$", "conout$", "CONSOLE", "NULL", "AUXX", "COMA", "a"]
        gaps = ["", " ", "  "]
        tails = ["", ".txt", ":s", "x", ".", " "]   # 20 x 3 x 6 = 360 segments, 720 spellings: well under the 32 KB env limit
        segments = ["".join(parts) for parts in itertools.product(stems, gaps, tails)]
        spellings, expected = [], []
        for seg in segments:
            stem = seg
            for sep in (".", ":"):
                stem = stem.split(sep, 1)[0]
            stem = stem.rstrip(" ")
            want_refused = stem.upper() in reserved or seg[-1] in ". "
            for spelled in ("\\\\?\\C:\\a\\" + seg + "\\r.json", "\\\\?\\C:\\a\\" + seg):
                spellings.append(spelled)
                expected.append(want_refused)
        # '|' separates the spellings in the helper's environment variable, so no generated segment may hold one.
        self.assertFalse(any("|" in s for s in spellings))
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            got = self._file_uri_local_paths(spellings, shell=shell)
            bad = [(s, want, have) for s, want, have in zip(spellings, expected, got) if (have == "THROW") != want]
            self.assertEqual(bad[:10], [], "%s: %d of %d spellings disagree with the oracle" % (label, len(bad), len(spellings)))

    def test_R5_dot_segments_and_unc_roots_follow_the_win32_root(self):
        """Adversary pass on 48eb2228 A1/A2. A1: '\\\\localhost\\C$\\..\\Windows\\r.json' became a file: URI whose own
        dot folding let '..' eat the share (LocalPath '\\\\localhost\\Windows\\r.json'); Win32 keeps the share as the
        root ('\\\\localhost\\C$\\Windows\\r.json'). A2: the server and share of '\\\\?\\UNC\\AUX\\share' or
        '\\\\?\\UNC\\srv.example.com.\\share' are the root, not file names, yet were refused as a device or a trailing
        dot. Differential over generated spellings against an exact oracle of the Win32 rules (probed with
        GetFullPath): plain UNC folds '.', '..' and empty segments below the share and never above it; a plain drive
        folds below 'X:\\'; a '\\\\.\\' device path folds too, but its root is only '\\\\.\\', so a '..' that would climb
        out of the drive or share has no file: form and is refused; a '\\\\?\\' path refuses '', '.', '..' segments, and
        its server and share are checked only for '', '.' and '..'. A share ending in a dot or space is refused in every
        spelling: the .NET Framework URI (Windows PowerShell 5.1) strips it. The URI lowercases the server."""
        import random
        rnd = random.Random(20261204)
        below_names = ["a", "b.json", "..", ".", "", "C$", "x y"]
        servers = ["srv", "AUX", "srv.example.com.", "NUL", "com1", "localhost"]
        shares = ["share", "C$", "AUX", "share.", "..", "."]

        def fold(segs, device):
            out = []
            for s in segs:
                if s in ("", "."):
                    continue
                if s == "..":
                    if out:
                        out.pop()
                    elif device:
                        return None
                    continue
                out.append(s)
            return out

        spellings, expected = [], []
        for _ in range(240):
            segs = [rnd.choice(below_names) for _ in range(rnd.randint(0, 4))]
            kind = rnd.choice(["unc", "drive", "dev-unc", "dev-drive", "ext-unc", "ext-drive"])
            if kind.endswith("unc"):
                server, share = rnd.choice(servers), rnd.choice(shares)
                lead = {"unc": "\\\\", "dev-unc": "\\\\.\\UNC\\", "ext-unc": "\\\\?\\UNC\\"}[kind]
                spelled = lead + server + "\\" + share + "\\" + "".join(s + "\\" for s in segs) + "r.json"
                root = "\\\\" + server.lower() + "\\" + share + "\\"
                # A share ending in a dot: Win32 keeps it, the .NET Framework URI strips it, so it is refused on both.
                bad_root = share in (".", "..") or share.endswith(".")
            else:
                lead = {"drive": "", "dev-drive": "\\\\.\\", "ext-drive": "\\\\?\\"}[kind]
                spelled = lead + "C:\\" + "".join(s + "\\" for s in segs) + "r.json"
                root = "C:\\"
                bad_root = False
            if kind.startswith("ext"):
                folded = None if any(s in ("", ".", "..") for s in segs) else list(segs)
            else:
                folded = fold(segs, kind.startswith("dev"))
            want = "THROW" if bad_root or folded is None else root + "\\".join(folded + ["r.json"])
            spellings.append(spelled)
            expected.append(want)
        self.assertFalse(any("|" in s for s in spellings))
        # The two findings' own inputs, verbatim.
        spellings += ["\\\\localhost\\C$\\..\\Windows\\r.json", "\\\\?\\UNC\\AUX\\share\\r.json",
                      "\\\\?\\UNC\\server.example.com.\\share\\r.json"]
        expected += ["\\\\localhost\\C$\\Windows\\r.json", "\\\\aux\\share\\r.json",
                     "\\\\server.example.com.\\share\\r.json"]
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            got = self._file_uri_local_paths(spellings, shell=shell)
            bad = [(s, want, have) for s, want, have in zip(spellings, expected, got) if have != want]
            self.assertEqual(bad[:10], [], "%s: %d of %d spellings disagree with the oracle" % (label, len(bad), len(spellings)))

    def test_R7_a_control_character_in_a_receipt_path_is_refused_never_dropped(self):
        """Adversary pass on f88cd18d A1: in '^//[?.]/(.*)$' the '$' matches before a final LF and '.' stops at it, so
        '\\\\?\\C:\\x\\receipt.json' + LF lost the LF and named the plain receipt.json, another file. Win32 file names
        cannot hold U+0001-U+001F, so such a path names no file and is refused. Differential over generated spellings
        (every prefix, every control character, at the end, in a segment and after the root) against an exact
        oracle: THROW iff the spelling holds a character in U+0001-U+001F; otherwise the plain-path LocalPath."""
        import random
        rnd = random.Random(20261206)
        controls = [chr(c) for c in range(1, 32)]
        spellings, expected = [], []
        for i in range(160):
            segs = [rnd.choice(["a", "b.json", "x y"]) for _ in range(rnd.randint(1, 3))]
            if rnd.random() < 0.5:
                prefix = rnd.choice(["", "\\\\?\\", "\\\\.\\", "//?/", "//./"])
                root = "C:\\"
                want_root = "C:\\"
            else:
                prefix = rnd.choice(["\\\\", "\\\\?\\UNC\\", "\\\\.\\UNC\\"])
                root = "srv\\share\\"
                want_root = "\\\\srv\\share\\"
            body = "\\".join(segs) + "\\r.json"
            inject = i % 4 != 3   # every fourth spelling is a control with no control character
            if inject:
                ch = controls[i % len(controls)]
                where = rnd.choice(["end", "segment", "root"])
                if where == "end":
                    body = body + ch
                elif where == "segment":
                    body = body.replace("r.json", "r" + ch + ".json")
                else:
                    body = ch + body
            spellings.append(prefix + root + body)
            expected.append("THROW" if inject else want_root + body)
        # The finding's own input, verbatim, and its siblings: CR, TAB and a LF before the file name.
        for tail in ("\n", "\r", "\t", "\r\n"):
            spellings.append("\\\\?\\C:\\receipt-fixture\\receipt.json" + tail)
            expected.append("THROW")
        self.assertFalse(any("|" in s for s in spellings))
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            got = self._file_uri_local_paths(spellings, shell=shell)
            bad = [(s, want, have) for s, want, have in zip(spellings, expected, got) if have != want]
            self.assertEqual(bad[:10], [], "%s: %d of %d spellings disagree with the oracle" % (label, len(bad), len(spellings)))
        # End to end: the plain file must not receive the receipt meant for the name with a LF in it.
        self._place(self.explicit_key)
        receipt = self.tmp / "um-r7-lf.json"
        inner = ("& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath ('%s' + [char]10); "
                 "exit $LASTEXITCODE") % (
            str(self.script).replace("'", "''"), str(self._hung_ssh()).replace("'", "''"),
            str(self.explicit_key).replace("'", "''"), ("\\\\?\\" + str(receipt)).replace("'", "''"))
        rc, out, text, _ = self._run_inner(inner)
        self.assertEqual(rc, 124, text)
        self.assertIn("timeout receipt not written", text)
        self.assertFalse(receipt.exists(), "the LF was dropped and the receipt landed in the plain file\n" + text)

    def test_R7_an_extended_path_with_a_forward_slash_anywhere_is_refused(self):
        """Adversary pass on f88cd18d A2: the '\\\\?\\' guard needed a backslash after 'C:' or 'UNC', so
        '\\\\?\\C:/x/sub/../r.json' fell to the normalizing device route and was folded to 'C:\\x\\r.json'. Under the
        exact '\\\\?\\' prefix Win32 does not normalize: '/' is a literal character there and the spelling names no
        ordinary file. Differential: the exact prefix with each separator after it drawn from '\\' and '/' (dot
        segments included) against an exact oracle: THROW iff a '/' follows the prefix or a segment is '', '.' or
        '..'; the '\\\\.\\' prefix with the same separators normalizes and is converted (control)."""
        import random
        rnd = random.Random(20261207)
        spellings, expected = [], []
        for _ in range(200):
            segs = [rnd.choice(["a", "sub", "..", ".", "n.json"]) for _ in range(rnd.randint(0, 3))]
            unc = rnd.random() < 0.5
            parts = (["UNC", "srv", "share"] if unc else ["C:"]) + segs + ["r.json"]
            seps = [rnd.choice(["\\", "\\", "/"]) for _ in range(len(parts) - 1)]
            tail = parts[0] + "".join(sep + p for sep, p in zip(seps, parts[1:]))
            root = "\\\\srv\\share\\" if unc else "C:\\"
            ext_bad = "/" in seps or any(s in ("", ".", "..") for s in segs)
            spellings.append("\\\\?\\" + tail)
            expected.append("THROW" if ext_bad else root + "\\".join(segs + ["r.json"]))
            folded = []
            for s in segs:
                if s == ".":
                    continue
                if s == "..":
                    if not folded:
                        folded = None
                        break
                    folded.pop()
                    continue
                folded.append(s)
            spellings.append("\\\\.\\" + tail)
            expected.append("THROW" if folded is None else root + "\\".join(folded + ["r.json"]))
        spellings += ["\\\\?\\C:/receipt-fixture/sub/../receipt.json",
                      "\\\\?\\UNC/localhost/C$/receipt-fixture/sub/../receipt.json",
                      "\\\\?\\C:/receipt.json", "\\\\?\\UNC/srv\\share\\r.json"]
        expected += ["THROW"] * 4
        self.assertFalse(any("|" in s for s in spellings))
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            got = self._file_uri_local_paths(spellings, shell=shell)
            bad = [(s, want, have) for s, want, have in zip(spellings, expected, got) if have != want]
            self.assertEqual(bad[:10], [], "%s: %d of %d spellings disagree with the oracle" % (label, len(bad), len(spellings)))

    def test_R7_matching_follows_the_filesystem_not_the_callers_culture(self):
        """Adversary pass on f88cd18d A3: under CurrentCulture tr-TR the case-insensitive -match folds 'I' to the
        dotless 'i', so 'FILESYSTEM::<key>' was not seen as the FileSystem provider (exit 1, yet Get-Item takes it) and
        'conin$.json' after '\\\\?\\' was not seen as the CONIN$ device. The reserved-name and dot-segment
        differentials of R4 and R5 must give the same answers under tr-TR as under the invariant culture."""
        key = self._place(self.tmp / "um_r7_culture_key")
        for spelled in ("FILESYSTEM::" + str(key), "MICROSOFT.POWERSHELL.CORE\\FILESYSTEM::" + str(key),
                        "filesystem::" + str(key)):
            with self.subTest(case="key " + spelled.split("::")[0]):
                inner = ("[System.Globalization.CultureInfo]::CurrentCulture = 'tr-TR'; "
                         "& '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath '%s'; exit $LASTEXITCODE") % (
                    str(self.script).replace("'", "''"), spelled.replace("'", "''"))
                rc, out, text, _ = self._run_inner(inner)
                self.assertEqual((rc, out), (0, str(key)), text)
        names = ["conin$", "CONIN$", "Conin$", "conout$", "lpt1", "LPT1", "com1", "nul", "con", "aux", "prn",
                 "console", "linux", "ifile", "IFILE", "coninx"]
        reserved = {"CONIN$", "CONOUT$", "LPT1", "COM1", "NUL", "CON", "AUX", "PRN"}
        spellings = ["\\\\?\\C:\\receipt-fixture\\" + n + ".json" for n in names]
        expected = ["THROW" if n.upper() in reserved else "C:\\receipt-fixture\\" + n + ".json" for n in names]
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            for culture in ("tr-TR", "az-Latn-AZ"):
                got = self._file_uri_local_paths(spellings, shell=shell, culture=culture)
                bad = [(s, want, have) for s, want, have in zip(spellings, expected, got) if have != want]
                self.assertEqual(bad, [], "%s %s: %d of %d disagree" % (label, culture, len(bad), len(spellings)))

    # ---- r8: fable key on fcc4a5c3 (B1 linguistic segment compare, B2 culture IndexOf, B3 timing sweep) --------

    IGNORABLES = ["\u00ad", "\u200b", "\u200c", "\u200d", "\ufeff", "\u2060", "\u034f", "\u0301"]

    def _file_uris(self, spellings, shell=None):
        """Feed each spelling to the script's own ConvertTo-UmSshFileUri and return the file: URI text itself, or
        'THROW'. The spellings travel percent-escaped and are unescaped in the shell, so U+0000 and any code point
        survive the environment block, and the URI comes back escaped (ASCII), so no console code page touches it."""
        from urllib.parse import quote
        inner = ("$ast = [System.Management.Automation.Language.Parser]::ParseFile('%s', [ref]$null, [ref]$null); "
                 "$fn = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -eq 'ConvertTo-UmSshFileUri' }, $true); "
                 ". ([scriptblock]::Create($fn.Extent.Text)); "
                 "foreach ($e in ($env:UM_R8_PATHS -split '\\|')) { try { ConvertTo-UmSshFileUri ([Uri]::UnescapeDataString($e)) } catch { 'THROW' } }") % (
            str(self.script).replace("'", "''"))
        rc, out, text, _ = self._run_inner(inner, {"UM_R8_PATHS": "|".join(quote(s, safe="") for s in spellings)}, shell=shell)
        self.assertEqual(rc, 0, text)
        lines = out.splitlines()
        self.assertEqual(len(lines), len(spellings), text)
        return lines

    @staticmethod
    def _uri_oracle(kind, segs, device_names=()):
        """The file: URI ConvertTo-UmSshFileUri must give, from the components, comparing ORDINALLY: only a segment
        that is exactly '', '.' or '..' is a dot segment. kind: plain/dev (fold below the root; dev refuses a '..'
        above it and a device name) or ext (literal: refuse '', '.', '..', a trailing dot or space, a device name)."""
        from urllib.parse import quote
        if kind == "ext":
            if any(s in ("", ".", "..") or s[-1] in ". " or s.upper() in device_names for s in segs):
                return "THROW"
            kept = list(segs)
        else:
            kept = []
            for s in segs:
                if s in ("", "."):
                    continue
                if s == "..":
                    if kept:
                        kept.pop()
                    elif kind == "dev":
                        return "THROW"
                    continue
                if kind == "dev" and s.upper() in device_names:
                    return "THROW"
                kept.append(s)
        return "file:///C:/" + "/".join(quote(s, safe="") for s in kept + ["r.json"])

    def test_R8_B1_a_segment_compares_ordinally_never_linguistically(self):
        """fable key on fcc4a5c3 B1: '', '.' and '..' were folded with PowerShell -eq (an InvariantCulture linguistic
        compare that ignores U+00AD, U+200B and other ignorable code points), so a folder named only by an ignorable
        character was dropped and '..' + U+200D popped its parent: the receipt went to another, existing file.
        Differential over generated segments (ignorables alone, before or after a dot pair, inside a name) against an
        ordinal oracle on the plain, '\\\\.\\' and '\\\\?\\' routes, then the key's two inputs end to end."""
        import random
        rnd = random.Random(20261208)
        ign = self.IGNORABLES
        pool = ["a", "n.json", "..", ".", ""] + ign + [".." + c for c in ign] + ["." + c for c in ign] + \
               [c + ".." for c in ign] + [c + c for c in ign] + ["b" + c for c in ign]
        spellings, expected = [], []
        for _ in range(300):
            segs = [rnd.choice(pool) for _ in range(rnd.randint(1, 4))]
            kind = rnd.choice(["plain", "dev", "ext"])
            lead = {"plain": "", "dev": "\\\\.\\", "ext": "\\\\?\\"}[kind]
            spellings.append(lead + "C:\\" + "".join(s + "\\" for s in segs) + "r.json")
            expected.append(self._uri_oracle(kind, segs))
        # The key's own inputs, verbatim.
        spellings += ["C:\\receipt-fixture\\\u00ad\\receipt.json", "C:\\receipt-fixture\\sub\\..\u200b\\receipt.json",
                      "C:\\receipt-fixture\\sub\\..\u200d\\receipt.json", "\\\\?\\C:\\a\\\u00ad\\r.json"]
        expected += ["file:///C:/receipt-fixture/%C2%AD/receipt.json", "file:///C:/receipt-fixture/sub/..%E2%80%8B/receipt.json",
                     "file:///C:/receipt-fixture/sub/..%E2%80%8D/receipt.json", "file:///C:/a/%C2%AD/r.json"]
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            got = self._file_uris(spellings, shell=shell)
            bad = [(s, want, have) for s, want, have in zip(spellings, expected, got) if have != want]
            self.assertEqual(bad[:10], [], "%s: %d of %d spellings disagree with the ordinal oracle" % (label, len(bad), len(spellings)))
        # End to end: each receipt lands in the folder its name gives, never in the plain receipt beside it.
        self._place(self.explicit_key)
        for label, built, folder in (("U+00AD folder", "'%s\\' + [char]0xAD + '\\um-r8-receipt.json'", self.tmp / "\u00ad"),
                                     ("'..' + U+200B", "'%s\\sub\\..' + [char]0x200B + '\\um-r8-receipt.json'", self.tmp / "sub" / "..\u200b"),
                                     ("'..' + U+200D", "'%s\\sub\\..' + [char]0x200D + '\\um-r8-receipt.json'", self.tmp / "sub" / "..\u200d")):
            with self.subTest(case=label):
                folder.mkdir(parents=True, exist_ok=True)
                decoy = self.tmp / "um-r8-receipt.json"
                inner = ("& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath (%s); exit $LASTEXITCODE") % (
                    str(self.script).replace("'", "''"), str(self._hung_ssh()).replace("'", "''"),
                    str(self.explicit_key).replace("'", "''"), built % str(self.tmp).replace("'", "''"))
                rc, out, text, _ = self._run_inner(inner)
                self.assertEqual(rc, 124, text)
                self.assertFalse(decoy.exists(), "the ignorable segment was folded and the plain receipt was written\n" + text)
                self.assertTrue((folder / "um-r8-receipt.json").is_file(), text)
                (folder / "um-r8-receipt.json").unlink()

    def test_R8_B1_sibling_a_key_segment_under_a_psdrive_compares_ordinally(self):
        """B1 sibling (um-ssh.ps1:112-113): Confine-UmSshToDrive folded a key's segments with -eq, so '<U+00AD>\\id'
        under UmAlias:\\ chose <alias>\\id and 'sub\\..<U+200D>\\id' popped 'sub'. Test-Path meant the literal folder."""
        from urllib.parse import quote
        alias = self.tmp / "alias"
        decoy = self._place(alias / "um_r8_id")
        cases = (("U+00AD folder", "([string][char]0xAD + '\\um_r8_id')", alias / "\u00ad" / "um_r8_id"),
                 ("'..' + U+200D", "('sub\\..' + [char]0x200D + '\\um_r8_id')", alias / "sub" / "..\u200d" / "um_r8_id"),
                 ("'..' + U+200B", "('sub\\..' + [char]0x200B + '\\um_r8_id')", alias / "sub" / "..\u200b" / "um_r8_id"))
        for label, spelled, real in cases:
            for present in (False, True):
                with self.subTest(case=label, present=present):
                    if present:
                        self._place(real)
                    inner = ("Set-Location -LiteralPath '%s'; New-PSDrive -Name UmAlias -PSProvider FileSystem -Root '%s' | Out-Null; "
                             "Set-Location 'UmAlias:\\'; $o = & '%s' -Command x -ResolveKeyOnly -SshPath 'none.exe' -KeyPath %s; "
                             "$rc = $LASTEXITCODE; if ($o) { 'URI ' + [Uri]::EscapeDataString([string]$o) }; exit $rc") % (
                        str(self.tmp).replace("'", "''"), str(alias).replace("'", "''"), str(self.script).replace("'", "''"), spelled)
                    rc, out, text, _ = self._run_inner(inner)
                    self.assertNotIn("URI " + quote(str(decoy), safe=""), out, "an ignorable segment was folded onto the decoy\n" + text)
                    if present:
                        self.assertEqual((rc, out), (0, "URI " + quote(str(real), safe="")), text)
                    else:
                        self.assertEqual(rc, 1, text)
                    if present:
                        real.unlink()

    def test_R8_B2_a_forward_slash_after_the_extended_prefix_is_found_ordinally(self):
        """fable key on fcc4a5c3 B2: $Full.IndexOf('/', 4) is a CurrentCulture search, which does not match a '/'
        that a combining or joining character follows, so '\\\\?\\C:\\a\\sub/' + U+0301 passed the r7 refusal. The
        '//' UNC test and the '~' test had the same shape. Differential: an extended path with '/' + one of those
        characters in any position is refused; '\\\\' + U+0301 + 'srv' names no server a file: URI can hold."""
        import random
        rnd = random.Random(20261209)
        marks = ["\u0301", "\u0300", "\u200d", "\u20dd", "\ufe0f", "\u00ad"]
        spellings, expected = [], []
        for _ in range(120):
            segs = [rnd.choice(["a", "sub", "n.json", "x"]) for _ in range(rnd.randint(1, 3))]
            pos = rnd.randrange(len(segs))
            segs[pos] = segs[pos] + "/" + rnd.choice(marks) + rnd.choice(["", "..", "b"])
            spellings.append("\\\\?\\C:\\" + "\\".join(segs) + "\\r.json")
            expected.append("THROW")
        spellings += ["\\\\?\\C:\\a\\sub/\u200d..\\r.json", "\\\\?\\C:\\a\\sub/\u0301x\\r.json",
                      "\\\\?\\UNC\\srv\\share\\sub/\u0301..\\r.json",
                      "\\\\\u0301srv\\share\\r.json", "//\u0301srv/share/r.json", "\\\\srv\\share\\r.json"]
        expected += ["THROW"] * 5 + ["file://srv/share/r.json"]
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            got = self._file_uris(spellings, shell=shell)
            bad = [(s, want, have) for s, want, have in zip(spellings, expected, got) if have != want]
            self.assertEqual(bad[:10], [], "%s: %d of %d spellings disagree" % (label, len(bad), len(spellings)))

    def test_R8_hardening_nul_and_device_names_after_the_device_prefix_are_refused(self):
        """Key hardening on fcc4a5c3: U+0000 was outside the refused control range (UM-SSH-RECEIPT-NUL-CHAR-REFUSE-1);
        '\\\\.\\C:\\x\\NUL' names a FILE called NUL (Win32 normalizes that prefix but never maps a device name there),
        while the plain spelling the URI needs is the NUL device, so the receipt was lost silently
        (UM-SSH-RECEIPT-DEVICE-PREFIX-DEVICE-NAME-1). Non-ASCII segments keep their exact bytes
        (UM-SSH-RECEIPT-NON-ASCII-SEGMENT-TEST-1)."""
        devices = {"CON", "PRN", "AUX", "NUL", "COM1", "LPT1", "CONIN$", "CONOUT$"}
        spellings, expected = [], []
        for lead in ("", "\\\\?\\", "\\\\.\\"):
            for at in ("C:\\a\\r.json\x00", "C:\\a\x00\\r.json", "C:\\\x00a\\r.json"):
                spellings.append(lead + at)
                expected.append("THROW")
        for name in ("NUL", "nul", "CON", "aux", "COM1", "lpt1", "CONIN$", "NUL.txt", "console", "nullx", "a"):
            for lead, kind in (("\\\\.\\", "dev"), ("//./", "dev"), ("//?/", "dev"), ("\\\\?\\", "ext")):
                sep = "/" if lead.startswith("//") else "\\"
                spellings.append(lead + "C:" + sep + "x" + sep + name + sep + "r.json")
                stem = name.split(".", 1)[0].upper()
                expected.append("THROW" if stem in devices else self._uri_oracle(kind, ["x", name]))
        for name in ("caf\u00e9", "\u65e5\u672c", "\u0130stanbul", "\U0001f600", "Stra\u00dfe", "a\u0301"):
            spellings.append("C:\\Users\\" + name + "\\AppData\\Local\\Temp\\r.json")
            expected.append(self._uri_oracle("plain", ["Users", name, "AppData", "Local", "Temp"]))
        for label, shell in (("pwsh", None), ("powershell 5.1", shutil.which("powershell"))):
            if label != "pwsh" and not shell:
                continue
            got = self._file_uris(spellings, shell=shell)
            bad = [(s, want, have) for s, want, have in zip(spellings, expected, got) if have != want]
            self.assertEqual(bad[:10], [], "%s: %d of %d spellings disagree" % (label, len(bad), len(spellings)))

    # The B3 sweep harness: the script's own functions on a FAKE clock. Wait-UmSshTaskFor (the one blocking wait) and
    # Start-UmSshSeamDelay (the cold-start seam) are replaced so a stage's work takes exactly the swept fake time: no
    # real sleep, so every point is deterministic and the whole sweep takes seconds.
    TIMING_HARNESS = r"""
param([string]$Script, [string]$Work)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Script, [ref]$null, [ref]$null)
foreach ($name in @('Format-UmSshOneLine', 'Test-UmSshExpired', 'Invoke-UmSshSessionPath', 'Confine-UmSshToDrive',
        'Resolve-UmSshKeyPath', 'Wait-UmSshTaskFor', 'Start-UmSshSeamDelay', 'Wait-UmSshTask', 'Invoke-UmSshBounded',
        'Test-UmSshKeyFile', 'ConvertTo-UmSshFileUri', 'Get-UmSshNative', 'New-UmSshReceiptJob', 'Initialize-UmSshReceiptWriter',
        'Write-UmSshReceipt')) {
    $fn = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq $name }, $true)
    if (-not $fn) { 'MISSING ' + $name; exit 3 }
    . ([scriptblock]::Create($fn.Extent.Text))
}
foreach ($v in @('existsMethod', 'fullPathMethod', 'sessionPathMethod', 'receiptGraceMs', 'casMethod', 'umSshNative')) {
    $as = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.AssignmentStatementAst] -and
        $a.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and $a.Left.VariablePath.UserPath -ceq $v }, $true)
    if (-not $as) { 'MISSING $' + $v; exit 3 }
    . ([scriptblock]::Create($as.Extent.Text))
}
'GRACE|' + $receiptGraceMs
# The production wait is either given the deadline (it reads the clock itself, in the expression that blocks) or, as on
# 2cb846d9, a grant computed by its caller, which a step in between (the gap) makes stale (adversary A1).
$waitFn = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq 'Wait-UmSshTaskFor' }, $true)
$global:grantIsDeadline = @($waitFn.Parameters | ForEach-Object { $_.Name.VariablePath.UserPath }) -ccontains 'DeadlineMs'
$global:fakeNow = [long]0
$global:gap = [long]0
$global:dur = @{}
$clock = New-Object psobject
Add-Member -InputObject $clock -MemberType ScriptProperty -Name ElapsedMilliseconds -Value { [long]$global:fakeNow }
function Wait-UmSshTaskFor([System.Threading.Tasks.Task]$Task, [long]$Arg, [string]$Stage) {
    [void]$Task.Wait(60000)   # the real work (a path lookup, a local file write) is fast; only the fake time counts
    $global:fakeNow += $global:gap   # time spent between the caller's last step and the block
    $Ms = if ($global:grantIsDeadline) { [Math]::Max(0, $Arg - $global:fakeNow) } else { $Arg }
    $d = [long]$global:dur[$Stage]
    if ($d -le $Ms) { $global:fakeNow += $d; return $true }
    $global:fakeNow += $Ms
    return $false
}
function Start-UmSshSeamDelay([int]$Ms) { $global:fakeNow += $Ms }
$stallMs = @{}
$stages = @('session-path', 'normalize', 'exists', 'temp-path', 'temp-dir', 'receipt')
# S1: one bounded wait. Deadline D, start s, work w and the gap before the block swept across the deadline.
$i = 0
foreach ($cfg in @(@(1000, 0), @(2000, 0), @(2000, 150))) { $D, $g = $cfg
  foreach ($s in (0..24 | ForEach-Object { $_ * 100 })) { foreach ($w in (0..24 | ForEach-Object { $_ * 100 })) {
    $stage = $stages[$i % $stages.Count]; $i++
    $global:fakeNow = [long]$s; $global:gap = [long]$g; $global:dur = @{ $stage = $w }
    $ok = Wait-UmSshTask ([System.Threading.Tasks.Task]::Delay(0)) $stage $D
    'S1|{0}|{1}|{2}|{3}|{4}|{5}' -f $D, $s, $w, $g, [int][bool]$ok, $global:fakeNow
} } }
$global:gap = [long]0
# S4: work that FAILED, observed before and at/after the deadline (adversary A4): its error only while time is left.
foreach ($s in 0, 1000, 1999, 2000, 2500) {
    $global:fakeNow = [long]$s; $global:dur = @{}
    $r = try { [string][int][bool](Wait-UmSshTask ([System.Threading.Tasks.Task]::FromException([System.Exception]::new('fault'))) 'normalize' 2000) } catch { 'THROW' }
    'S4|2000|{0}|{1}' -f $s, $r
}
# S2: key resolution under the call's budget (session lookup, normalize, exists share it).
$budgetMs = [long]2000
$key = Join-Path $Work 'um_r8_key'
$steps = 0..6 | ForEach-Object { $_ * 400 }
foreach ($kind in 'plain', 'provider') {
    $p = if ($kind -ceq 'plain') { $key } else { 'FileSystem::' + $key }
    foreach ($a in $(if ($kind -ceq 'plain') { @(0) } else { $steps })) { foreach ($b in $steps) { foreach ($c in $steps) {
        $global:fakeNow = [long]0; $global:dur = @{ 'session-path' = $a; 'normalize' = $b; 'exists' = $c }
        $r = Test-UmSshKeyFile $p
        $res = if ($null -eq $r) { 'TIMEOUT' } elseif ($r) { 'FOUND' } else { 'NONE' }
        'S2|{0}|{1}|{2}|{3}|{4}|{5}' -f $kind, $a, $b, $c, $res, $global:fakeNow
    } } }
}
# S3: the timeout receipt after the budget is spent: cold start (when not yet warmed), session lookup and write
# share the post-budget grace.
# The writer times its own start and its mutex wait with a REAL stopwatch; this clock is fake, so it is handed a grace
# that real setup time cannot spend (that side is swept by test_R14_the_wait_for_the_mutex_is_what_is_left_of_the_grace).
$scriptJob = ${function:New-UmSshReceiptJob}
function New-UmSshReceiptJob { $a = @($args); if ($a.Count -ge 6) { $a[5] = [long]600000 }; & $scriptJob @a }
$T0 = [long]5000
$receipt = Join-Path $Work 'um-r8-receipt.json'
$bSteps = 0..12 | ForEach-Object { $_ * 200 }
$rows = @()
foreach ($cold in 'warm', 0, 1000, 1900, 2000, 2100, 3000) { foreach ($b in $bSteps) { $rows += , @('plain', $cold, 0, $b) } }
foreach ($a in $bSteps) { foreach ($b in $bSteps) { $rows += , @('provider', 'warm', $a, $b) } }
foreach ($a in $steps) { foreach ($b in $steps) { $rows += , @('provider', 1000, $a, $b) } }
foreach ($row in $rows) {
    $kind, $cold, $a, $b = $row
    $p = if ($kind -ceq 'plain') { $receipt } else { 'FileSystem::' + $receipt }
    $script:receiptWarm = ($cold -is [string])
    $stallMs = if ($cold -is [string]) { @{} } else { @{ 'receipt-cold' = [int]$cold } }
    $global:fakeNow = $T0; $global:dur = @{ 'session-path' = $a; 'receipt' = $b }
    $sw = New-Object System.IO.StringWriter
    $old = [Console]::Error
    [Console]::SetError($sw)
    try { Write-UmSshReceipt $p '{"outcome": "timeout"}' } finally { [Console]::SetError($old) }
    $note = $sw.ToString()
    $res = if ($note -cmatch 'not written within') { 'STALL' } elseif ($note) { 'ERROR ' + ($note -replace '\s+', ' ') } else { 'WRITTEN' }
    'S3|{0}|{1}|{2}|{3}|{4}|{5}' -f $kind, $cold, $a, $b, $res, ($global:fakeNow - $T0)
}
# S5: the cold start before ssh (adversary A2): no warming work starts once its deadline is reached.
function Format-UmSshOneLine([string]$Text) { if ($Text -ceq 'warm') { $global:warmed++ }; $Text }
foreach ($s in 0, 1000, 1900, 2000, 2100) { foreach ($c in 0, 50, 100, 200, 1000, 3000) {
    $script:receiptWarm = $false; $stallMs = @{ 'receipt-cold' = $c }; $global:fakeNow = [long]$s; $global:warmed = 0
    Initialize-UmSshReceiptWriter 2000
    'S5|2000|{0}|{1}|{2}|{3}' -f $s, $c, $global:warmed, $global:fakeNow
} }
# S6: the time spent setting up the writer, swept across the grace: no writer starts once the grace is spent.
$realJob = ${function:New-UmSshReceiptJob}
function New-UmSshReceiptJob { $global:fakeNow += $global:setup; & $realJob @args }
function Format-UmSshOneLine([string]$Text) { $Text }
$n = 0
foreach ($ms in (0..26 | ForEach-Object { $_ * 100 })) {
    $script:receiptWarm = $true; $stallMs = @{}; $global:fakeNow = $T0; $global:gap = [long]0; $global:dur = @{}
    $global:setup = [long]$ms
    $late = Join-Path $Work ('um-r8-setup-{0}-{1}.json' -f ([Guid]::NewGuid().ToString('N')), $n++)
    $sw = New-Object System.IO.StringWriter
    $old = [Console]::Error
    [Console]::SetError($sw)
    try { Write-UmSshReceipt $late '{"outcome": "timeout"}' } finally { [Console]::SetError($old) }
    'S6|{0}|{1}' -f $ms, [int][System.IO.File]::Exists($late)
}
'END'
"""

    TIMING_MUTANTS = (
        ("no deadline re-check after the wait", "if (-not $done -or (Test-UmSshExpired $DeadlineMs)) { return $false }", "if (-not $done) { return $false }"),
        ("a fault seen after the deadline is rethrown", "catch { if (Test-UmSshExpired $DeadlineMs) { return $false }; throw }", "catch { throw }"),
        ("warming starts after the deadline", "if (Test-UmSshExpired $DeadlineMs) { return }", "if ($false) { return }"),
        ("a longer grace than the stated 2 s", "$receiptGraceMs = 2000", "$receiptGraceMs = 2500"),
        ("cold-start delay not capped by the deadline", "[Math]::Min($stallMs['receipt-cold'], $leftMs)", "$stallMs['receipt-cold']"),
        ("cold start not charged to the grace", "Initialize-UmSshReceiptWriter $deadline", "Initialize-UmSshReceiptWriter ($deadline + 60000)"),
        ("receipt write waited on the spent budget", "'receipt' $deadline", "'receipt' $budgetMs"),
        ("receipt path lookup waited on the spent budget", "Resolve-UmSshKeyPath $Path $deadline", "Resolve-UmSshKeyPath $Path $budgetMs"),
        ("a writer started after the grace", "if (Test-UmSshExpired $deadline) { [Console]", "if ($false) { [Console]"),
    )

    @staticmethod
    def _timing_oracle(line, grace=2000):
        """Exact expected result for one harness line: each bounded wait takes min(work, what is left of its
        deadline); it succeeds iff the work fits AND the clock is still before the deadline afterwards (a result at
        the deadline is refused). Returns (expected fields, end time bound) for the line."""
        def chain(t, deadline, works):
            for w in works:
                left = max(0, deadline - t)
                if w > left:
                    return False, t + left
                t += w
                if t >= deadline:
                    return False, t
            return True, t
        f = line.split("|")
        if f[0] == "S1":
            D, s, w, g = int(f[1]), int(f[2]), int(f[3]), int(f[4])
            ok, end = chain(s + g, D, [w])
            return "S1|%d|%d|%d|%d|%d|%d" % (D, s, w, g, int(ok), end), max(s + g, D)
        if f[0] == "S4":
            D, s = int(f[1]), int(f[2])
            return "S4|%d|%d|%s" % (D, s, "0" if s >= D else "THROW"), None
        if f[0] == "S6":
            setup = int(f[1])
            return "S6|%d|%d" % (setup, int(setup < grace)), None
        if f[0] == "S5":
            D, s, c = int(f[1]), int(f[2]), int(f[3])
            t = s + min(c, max(0, D - s))
            return "S5|%d|%d|%d|%d|%d" % (D, s, c, int(t < D), t), max(s, D)
        if f[0] == "S2":
            kind, a, b, c = f[1], int(f[2]), int(f[3]), int(f[4])
            ok, end = chain(0, 2000, ([a] if kind == "provider" else []) + [b, c])
            return "S2|%s|%d|%d|%d|%s|%d" % (kind, a, b, c, "FOUND" if ok else "TIMEOUT", end), 2000
        kind, cold, a, b = f[1], f[2], int(f[3]), int(f[4])
        t = 0 if cold == "warm" else min(int(cold), grace)
        ok, end = chain(t, grace, ([a] if kind == "provider" else []) + [b])
        return "S3|%s|%s|%d|%d|%s|%d" % (kind, cold, a, b, "WRITTEN" if ok else "STALL", end), grace

    def _timing_sweep(self, script_text, shell=None):
        """Run the harness over script_text; return (disagreements, points, over-the-bound lines)."""
        mutant = self.tmp / ("um-ssh-sweep-%d.ps1" % len(list(self.tmp.glob("um-ssh-sweep-*.ps1"))))
        mutant.write_text(script_text, encoding="ascii")
        harness = self.tmp / "um-r8-timing-harness.ps1"
        harness.write_text(self.TIMING_HARNESS, encoding="ascii")
        work = self.tmp / "sweep-work"
        work.mkdir(exist_ok=True)
        self._place(work / "um_r8_key")
        result = _run_child([shell or self.pwsh, "-NoProfile", "-NonInteractive", "-File", self._utf8_file(harness),
                             "-Script", str(mutant), "-Work", str(work)], timeout=600,
                            env=dict(os.environ, USERPROFILE=str(self.profile)), cwd=str(self.tmp))
        lines = result.stdout.splitlines()
        text = result.stdout[-3000:] + result.stderr[-3000:]
        if result.returncode != 0 or not lines or lines[-1] != "END":
            return None, 0, text
        grace = int(lines[0].split("|")[1])
        bad = []
        for line in lines[1:-1]:
            want, bound = self._timing_oracle(line)
            if line != want:
                bad.append((line, want))
            if bound is None:
                continue
            end = int(line.split("|")[-1])
            if end > bound or (line.startswith("S3") and end > grace):
                bad.append((line, "returned past its bound of %d ms" % min(bound, grace) if line.startswith("S3") else bound))
        return bad, len(lines) - 2, text

    def test_R8_B3_timing_sweep_every_bounded_wait_across_its_deadline(self):
        """fable key on fcc4a5c3 B3 (catalogue TB-01): every timing test was a single instant. This sweep runs the
        script's own Wait-UmSshTask, Test-UmSshKeyFile, Initialize-UmSshReceiptWriter and Write-UmSshReceipt on a fake
        clock, with each stage's work, the start time and the cold start swept from 0 to past the bound on both sides
        (S1: 2 deadlines x 25 starts x 25 durations, 100 ms steps; S2: session lookup, normalize and exists under the
        2 s budget, 400 ms steps; S3: cold start, session lookup and receipt write after the budget, 200 ms steps),
        against an exact oracle of the stated bounds (um-ssh.ps1:30 and :321: the receipt gets at most 2 s more; a
        stage never waits past its deadline; a result at the deadline is refused). RED side: seven mutants that each
        break one bound must each disagree with the oracle somewhere, so the sweep is not vacuous."""
        source = UM_SSH.read_text(encoding="ascii")
        self.assertIn("$receiptGraceMs = 2000", source, "the stated 2 s grace (um-ssh.ps1:30) is the oracle's bound")
        # The harness replaces the one blocking primitive, so its production body is pinned: the grant is read from the
        # clock inside the expression that blocks (adversary pass on 2cb846d9 A1), never handed in by a caller.
        self.assertIn("$Task.Wait([int][Math]::Min([int]::MaxValue, [Math]::Max(0, $DeadlineMs - $clock.ElapsedMilliseconds)))", source)
        shells = [("pwsh", None)]
        if shutil.which("powershell"):
            shells.append(("powershell 5.1", shutil.which("powershell")))
        for label, shell in shells:
            with self.subTest(shell=label):
                bad, points, text = self._timing_sweep(source, shell=shell)
                self.assertIsNotNone(bad, text)
                self.assertEqual(points, 1875 + 5 + 392 + 309 + 30 + 27, text)   # S1 + S4 + S2 + S3 + S5 + S6: every point
                self.assertEqual(bad[:10], [], "%s: %d of %d sweep points disagree with the oracle" % (label, len(bad), points))
        for name, old, new in self.TIMING_MUTANTS:
            with self.subTest(mutant=name):
                self.assertEqual(source.count(old), 1, "mutant site moved: " + old)
                bad, points, text = self._timing_sweep(source.replace(old, new))
                self.assertIsNotNone(bad, text)
                self.assertNotEqual(bad, [], "the sweep did not see the mutant '%s'" % name)

    def test_R8_A5_a_known_hosts_folder_failure_honours_error_action_stop(self):
        """Adversary pass on 2cb846d9 A5: base created the known_hosts folder with New-Item -Force, which a caller's
        -ErrorAction Stop turned into a stop; the bounded CreateDirectory logged the fault and started ssh anyway. A
        regular file where the folder belongs: under Stop the call stops before ssh, otherwise it reports and goes on."""
        self._place(self.explicit_key)
        tmpdir = self.tmp / "um-r8-a5-temp"
        tmpdir.mkdir()
        (tmpdir / "mlv-app-ultra-magnus-ssh").write_text("a file, not a folder\n", encoding="ascii")
        marker = self.tmp / "um-r8-a5-ssh-ran.txt"
        stub = self.tmp / "um-r8-a5-ssh.cmd"
        stub.write_text("@echo ran> \"%s\"\r\n@exit /b 7\r\n" % marker, encoding="ascii")
        env = {"TMP": str(tmpdir), "TEMP": str(tmpdir)}
        for label, extra, stops in (("-ErrorAction Stop", " -ErrorAction Stop", True), ("default", "", False)):
            with self.subTest(case=label):
                marker.unlink(missing_ok=True)
                inner = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 30 -KeyPath '%s'%s; exit $LASTEXITCODE" % (
                    str(self.script).replace("'", "''"), str(stub).replace("'", "''"),
                    str(self.explicit_key).replace("'", "''"), extra)
                rc, out, text, _ = self._run_inner(inner, env)
                if stops:
                    self.assertNotEqual(rc, 7, text)
                    self.assertFalse(marker.exists(), "ssh started although -ErrorAction Stop met the folder failure\n" + text)
                else:
                    self.assertEqual(rc, 7, text)
                    self.assertTrue(marker.exists(), text)
                    self.assertIn("could not create", text)

    def test_R4_a_failed_receipt_write_says_why_instead_of_staying_silent(self):
        """r3 finding: the receipt write's bare catch swallowed every failure, so a missing receipt could not be
        explained (the hosted log held no um-ssh stderr to tell a stall from a throw). A write that fails (here:
        the folder does not exist) now says so on stderr; the exit code stays 124."""
        self._place(self.explicit_key)
        receipt = self.tmp / "no-such-folder" / "um-r4-fail.json"
        rc, out, text, elapsed = self._run_inner(self._receipt_inner(receipt, 2))
        self.assertEqual(rc, 124, text)
        self.assertFalse(receipt.exists(), text)
        self.assertIn("timeout receipt not written:", text)
        self.assertIn("no-such-folder", text)

    # ---- CI-FLAKE-UM-SSH-RECEIPT-EMPTY-READ-1: the receipt name never holds an empty or cut record ---------

    OLDER = '{"outcome": "older-record"}'

    @staticmethod
    def _receipt_seen(receipt, rc, text):
        """What a row saw of a receipt, so that a failure names its cause: exit code, size, file times, output."""
        try:
            st = os.stat(receipt)
            seen = "size=%d created=%.3f modified=%.3f read_at=%.3f" % (st.st_size, st.st_ctime, st.st_mtime, time.time())
        except OSError as error:
            seen = "stat failed: %s" % error
        return "rc=%s %s\n%s" % (rc, seen, text)

    def _shells(self):
        winps = shutil.which("powershell")
        return [("pwsh", None)] + ([("powershell 5.1", winps)] if winps else [])

    def _receipt_folder(self, older):
        folder = self.tmp / ("receipt-%d" % len(list(self.tmp.glob("receipt-*"))))
        folder.mkdir()
        receipt = folder / "um-r12.json"
        if older:
            receipt.write_text(self.OLDER, encoding="ascii")
        return folder, receipt

    def test_R12_a_call_that_ends_half_way_through_the_receipt_leaves_no_empty_one(self):
        """The writer is held between opening its file and writing it (seam receipt-write), the call gives up after
        the grace and the process ends, as on a loaded host. The receipt name then held a 0-byte file (the hosted
        failure of test_H5: the file was there and read ''). It must hold nothing, or the older record, whole."""
        self._place(self.explicit_key)
        for label, shell in self._shells():
            for older in (False, True):
                with self.subTest(shell=label, older=older):
                    _, receipt = self._receipt_folder(older)
                    rc, out, text, _ = self._run_inner(self._receipt_inner(receipt, 2),
                                                       {"MLV_UM_SSH_TEST_STALL": "receipt-write=60000"}, shell=shell)
                    self.assertEqual(rc, 124, text)
                    self.assertIn("timeout receipt not written within 2 s", text)
                    have = receipt.read_text(encoding="ascii") if receipt.exists() else None
                    self.assertEqual(have, self.OLDER if older else None, self._receipt_seen(receipt, rc, text))

    def test_R12_a_reader_during_the_receipt_write_sees_no_empty_or_cut_record(self):
        """The same hold in a long-lived host, where the half-way point is observed and not assumed: once the writer's
        new file is there (bounded poll), the receipt name is absent or holds the older record. When the writer ends
        it was abandoned: the name is unchanged and the new file is gone."""
        self._place(self.explicit_key)
        for label, shell in self._shells():
            for older in (False, True):
                with self.subTest(shell=label, older=older):
                    folder, receipt = self._receipt_folder(older)
                    inner = (
                        "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s'; $rc = $LASTEXITCODE; "
                        "function New-Files { @(Get-ChildItem -LiteralPath '%s' -Filter '*.um-ssh-tmp').Count }; "
                        "function Show-Name([string]$Tag) { $f = '%s'; if (Test-Path -LiteralPath $f) { $Tag + '|' + [System.IO.File]::ReadAllText($f) } else { $Tag + '|ABSENT' } }; "
                        "$end = [DateTime]::UtcNow.AddSeconds(30); while (($n = New-Files) -eq 0 -and [DateTime]::UtcNow -lt $end) { Start-Sleep -Milliseconds 50 }; "
                        "'NEW|' + $n; Show-Name 'HALF'; "
                        "$end = [DateTime]::UtcNow.AddSeconds(30); while (($n = New-Files) -ne 0 -and [DateTime]::UtcNow -lt $end) { Start-Sleep -Milliseconds 50 }; "
                        "'NEW|' + $n; Show-Name 'AFTER'; exit $rc") % (
                        str(self.script).replace("'", "''"), str(self._hung_ssh()).replace("'", "''"),
                        str(self.explicit_key).replace("'", "''"), str(receipt).replace("'", "''"),
                        str(folder).replace("'", "''"), str(receipt).replace("'", "''"))
                    # 20 s, not 8: a loaded host must still see the writer's file before the hold clears.
                    rc, out, text, _ = self._run_inner(inner, {"MLV_UM_SSH_TEST_STALL": "receipt-write=20000"}, shell=shell)
                    self.assertEqual(rc, 124, text)
                    name = self.OLDER if older else "ABSENT"
                    self.assertEqual(out.splitlines(), ["NEW|1", "HALF|" + name, "NEW|0", "AFTER|" + name], text)
                    self.assertIn("abandoned before it replaced the file", text)

    def test_R12_a_receipt_that_cannot_be_written_keeps_the_older_one_whole(self):
        """A real write failure, no seam: this process holds the older receipt open with a byte-range lock, so it can
        be neither written into nor replaced. It was emptied first (SetLength 0) and left at 0 bytes. Now it stays
        whole, the call says so and exits 124, and leaves no other file. A host too slow to finish inside the grace
        says 'not written within' instead: the older record must still be whole, and still no other file is left.
        Replacing an older receipt is covered, without a grace, by
        test_R9_A3_receipt_writer_claim_is_exact_at_every_interleaving."""
        import msvcrt
        self._place(self.explicit_key)
        for label, shell in self._shells():
            with self.subTest(shell=label):
                folder, receipt = self._receipt_folder(True)
                inner = self._receipt_inner(receipt, 2)
                with open(receipt, "rb") as held:
                    msvcrt.locking(held.fileno(), msvcrt.LK_NBLCK, 4096)
                    try:
                        rc, out, text, _ = self._run_inner(inner, shell=shell)
                    finally:
                        held.seek(0)
                        msvcrt.locking(held.fileno(), msvcrt.LK_UNLCK, 4096)
                self.assertEqual(rc, 124, text)
                self.assertEqual(receipt.read_text(encoding="ascii"), self.OLDER, self._receipt_seen(receipt, rc, text))
                self.assertIn("timeout receipt not written", text)
                others = [p.name for p in folder.iterdir() if p.name != receipt.name]
                self.assertEqual(others, [], text)
                # The line above also holds for a writer that never got as far as the file. The writer on its own, with
                # no grace, sees the RENAME refused: a lock past the record's end lets it be read, and the holder's
                # handle does not share delete.
                rows, work = self._job_rows(r"""
$f = Join-Path $Work 'held.json'
[System.IO.File]::WriteAllText($f, '{"atUtc": "2000-01-01T00:00:00.0000000Z", "name": "older"}')
$h = [System.IO.FileStream]::new($f, 'Open', 'Read', 'ReadWrite')
$h.Lock(1048576, 1)
try {
    $job = New-UmSshReceiptJob $f (Get-Bytes '2020-01-01T00:00:00.0000000Z' 'new') 0
    'R|' + $(try { [void]$job.Write.Invoke(); 'ok' } catch { 'refused|{0:X8}' -f $_.Exception.GetBaseException().HResult })
} finally { $h.Dispose() }
'H|' + [System.IO.File]::ReadAllText($f)
""", shell)
                self.assertEqual(rows, ["R|refused|80070005",
                                        'H|{"atUtc": "2000-01-01T00:00:00.0000000Z", "name": "older"}'], rows)
                self.assertEqual([p.name for p in work.iterdir()], ["held.json"])

    def test_R12_an_older_writer_held_after_its_claim_never_replaces_a_newer_receipt(self):
        """The hold that outlasts the grace (the hold that ends within it: test_R14_a_newer_writer_waits_out_...).
        Call 1 is held between its claim and the move (seam receipt-place) in a long-lived host, and call 2 runs
        meanwhile. Call 2 waits out its own grace for that writer, then says its record was not written; it never
        reports a record that call 1 then replaces. Call 1's whole record lands, and no other file is left."""
        self._place(self.explicit_key)
        for label, shell in self._shells():
            with self.subTest(shell=label):
                folder, receipt = self._receipt_folder(False)
                call = "& '%s' -Command x -SshPath '%s' -TimeoutSeconds %%d -KeyPath '%s' -ReceiptPath '%s'" % (
                    str(self.script).replace("'", "''"), str(self._hung_ssh()).replace("'", "''"),
                    str(self.explicit_key).replace("'", "''"), str(receipt).replace("'", "''"))
                inner = ("$env:MLV_UM_SSH_TEST_STALL = 'receipt-place=20000'; " + (call % 2) + "; "
                         "$env:MLV_UM_SSH_TEST_STALL = $null; " + (call % 3) + "; "
                         "$end = [DateTime]::UtcNow.AddSeconds(60); "
                         "while (@(Get-ChildItem -LiteralPath '%s' -Filter '*.um-ssh-tmp').Count -ne 0 -and [DateTime]::UtcNow -lt $end) "
                         "{ Start-Sleep -Milliseconds 100 }; exit 0") % str(folder).replace("'", "''")
                rc, out, text, _ = self._run_inner(inner, shell=shell)
                self.assertEqual(rc, 0, text)
                self.assertIn("a late write may still land", text)
                self.assertEqual(text.count("timeout receipt not written"), 2, "call 2 did not report its failed write\n" + text)
                self.assertIn('"timeoutSeconds":', receipt.read_text(encoding="ascii"), text)
                self.assertEqual(json.loads(receipt.read_text(encoding="ascii"))["timeoutSeconds"], 2, text)
                self.assertEqual([p.name for p in folder.iterdir()], [receipt.name], text)

    def test_R12_calls_that_end_half_way_leave_no_new_file(self):
        """Every call that ends before its writer is done left one more file beside the receipt. The new file is marked
        delete-on-close until it is renamed, so three such calls leave none, and the next call writes as usual."""
        self._place(self.explicit_key)
        folder, receipt = self._receipt_folder(True)
        inner = self._receipt_inner(receipt, 2)
        for _ in range(3):
            rc, out, text, _ = self._run_inner(inner, {"MLV_UM_SSH_TEST_STALL": "receipt-write=60000"})
            self.assertEqual(rc, 124, text)
        self.assertEqual([p.name for p in folder.iterdir()], [receipt.name], text)
        self.assertEqual(receipt.read_text(encoding="ascii"), self.OLDER, text)
        rc, out, text, _ = self._run_inner(inner)
        self.assertEqual(rc, 124, text)
        self.assertEqual([p.name for p in folder.iterdir()], [receipt.name], text)
        self.assertIn('"outcome"', receipt.read_text(encoding="ascii"), self._receipt_seen(receipt, rc, text))

    def test_R12_the_move_into_place_is_one_rename_on_both_hosts(self):
        """File.Replace on Windows PowerShell 5.1 needed an Exists check first (a receipt moved away in between failed
        the write) and, with no backup name, a half-way failure (ERROR_UNABLE_TO_MOVE_REPLACEMENT) could lose both
        files. Neither can be injected, so this is a source pin: the writer asks for no Replace and no Exists, and no
        move by path name; the one rename is made on its own handle."""
        source = UM_SSH.read_text(encoding="ascii")
        body = source[source.index("function Get-UmSshNative"):source.index("function ConvertTo-UmSshFileUri")]
        self.assertNotIn("GetMethod('Replace'", body)
        self.assertNotIn("GetMethod('Exists'", body)
        self.assertNotIn("GetMethod('Move'", body)
        self.assertNotIn("'MoveFileExW'", body)
        self.assertIn("'SetFileInformationByHandle'", body)

    # ---- review of 45c464cc (PR #1227): who owns the new file, and which writer's record stays ------------

    def test_R13_a_file_beside_the_receipt_is_never_taken_for_the_new_file(self):
        """The new file had a name made from the receipt's ('<receipt>.um-ssh-tmp'), opened with FileMode.Create: a
        completed receipt that a caller kept under that name was truncated and then moved away."""
        self._place(self.explicit_key)
        for label, shell in self._shells():
            with self.subTest(shell=label):
                folder, receipt = self._receipt_folder(False)
                other = folder / (receipt.name + ".um-ssh-tmp")
                other.write_text(self.OLDER, encoding="ascii")
                rc, out, text, _ = self._run_inner(self._receipt_inner(receipt, 2), shell=shell)
                self.assertEqual(rc, 124, text)
                self.assertTrue(other.is_file(), "the other receipt is gone\n" + text)
                self.assertEqual(other.read_text(encoding="ascii"), self.OLDER, text)
                self.assertIn('"outcome"', receipt.read_text(encoding="ascii"), text)
                self.assertEqual(sorted(p.name for p in folder.iterdir()), sorted([receipt.name, other.name]), text)

    def test_R13_nobody_can_move_or_replace_the_new_file_while_its_writer_holds_it(self):
        """The writer shared delete on its new file and moved it by NAME, so a file renamed aside and replaced under the
        same name would be the one put in place. The rename is now made on the writer's own handle, and no other open of
        the file (read, rename or delete) succeeds while it is held."""
        self._place(self.explicit_key)
        for label, shell in self._shells():
            with self.subTest(shell=label):
                folder, receipt = self._receipt_folder(False)
                inner = (
                    "& '%s' -Command x -SshPath '%s' -TimeoutSeconds 2 -KeyPath '%s' -ReceiptPath '%s'; $rc = $LASTEXITCODE; "
                    "$end = [DateTime]::UtcNow.AddSeconds(30); "
                    "while (($new = @(Get-ChildItem -LiteralPath '%s' -Filter '*.um-ssh-tmp')).Count -eq 0 -and [DateTime]::UtcNow -lt $end) "
                    "{ Start-Sleep -Milliseconds 50 }; 'NEW|' + $new.Count; "
                    "try { [System.IO.File]::Move($new[0].FullName, $new[0].FullName + '.aside'); 'MOVED' } catch { 'HELD' }; "
                    "$end = [DateTime]::UtcNow.AddSeconds(60); "
                    "while (@(Get-ChildItem -LiteralPath '%s' -Filter '*.um-ssh-tmp*').Count -ne 0 -and [DateTime]::UtcNow -lt $end) "
                    "{ Start-Sleep -Milliseconds 100 }; exit $rc") % (
                    str(self.script).replace("'", "''"), str(self._hung_ssh()).replace("'", "''"),
                    str(self.explicit_key).replace("'", "''"), str(receipt).replace("'", "''"),
                    str(folder).replace("'", "''"), str(folder).replace("'", "''"))
                rc, out, text, _ = self._run_inner(inner, {"MLV_UM_SSH_TEST_STALL": "receipt-place=10000"}, shell=shell)
                self.assertEqual(rc, 124, text)
                self.assertEqual(out.splitlines(), ["NEW|1", "HELD"], text)
                self.assertIn('"outcome"', receipt.read_text(encoding="ascii"), text)
                self.assertEqual([p.name for p in folder.iterdir()], [receipt.name], text)

    # Writers on their own, against an exact oracle of which record stays under the receipt name.
    ORDER_HARNESS = r"""
param([string]$Script, [string]$Work)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Script, [ref]$null, [ref]$null)
foreach ($v in @('receiptOpenMethod', 'casMethod', 'umSshNative')) {
    $as = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.AssignmentStatementAst] -and
        $a.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and $a.Left.VariablePath.UserPath -ceq $v }, $true)
    if ($as) { . ([scriptblock]::Create($as.Extent.Text)) }
}
foreach ($name in @('Get-UmSshNative', 'New-UmSshReceiptJob')) {
    $fn = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq $name }, $true)
    if ($fn) { . ([scriptblock]::Create($fn.Extent.Text)) }
}
$ascii = [System.Text.Encoding]::ASCII
function Get-Record([string]$Stamp, [string]$Name) {
    if ($Stamp) { '{"atUtc": "' + $Stamp + '", "name": "' + $Name + '"}' } else { 'plain ' + $Name }
}
function Start-Writer($Job) { [System.Threading.Tasks.Task]::Run($Job.Write) }
function Wait-Writer($Task) { try { if (-not $Task.Wait(30000)) { return 'pending' }; 'ok' } catch { 'refused' } }
function Read-Name([string]$Path) { if ([System.IO.File]::Exists($Path)) { [System.IO.File]::ReadAllText($Path) } else { 'ABSENT' } }
$old = '2020-01-01T00:00:00.0000000Z'; $mid = '2021-01-01T00:00:00.0000000Z'; $new = '2022-01-01T00:00:00.0000000Z'
# A: the older writer is held before it opens anything; the newer one lands meanwhile. The older must not replace it.
$f = Join-Path $Work 'um-r13-late.json'
$a = New-UmSshReceiptJob $f $ascii.GetBytes((Get-Record $old 'A')) 2000
$at = Start-Writer $a
[System.Threading.Thread]::Sleep(200)
$bt = Start-Writer (New-UmSshReceiptJob $f $ascii.GetBytes((Get-Record $new 'B')) 0)
$br = Wait-Writer $bt
$ar = Wait-Writer $at
'A|{0}|{1}|{2}' -f $br, $ar, (Read-Name $f)
# B: the older writer is abandoned and still holds its new file when a newer one arrives. The newer one must land.
$f = Join-Path $Work 'um-r13-busy.json'
$a = New-UmSshReceiptJob $f $ascii.GetBytes((Get-Record $old 'A')) 0 3000
$at = Start-Writer $a
[System.Threading.Thread]::Sleep(500)
$ab = $a.Abandon.Invoke()
$br = Wait-Writer (Start-Writer (New-UmSshReceiptJob $f $ascii.GetBytes((Get-Record $new 'B')) 0))
$ar = Wait-Writer $at
'B|{0}|{1}|{2}|{3}' -f $ab, $br, $ar, (Read-Name $f)
# C: generated sequences of writers, one after another, over every kind of record already under the name.
$rng = [System.Random]::new(1227)
$pool = @($old, $mid, $new, '2999-01-01T00:00:00.0000000Z', '')
for ($i = 0; $i -lt 120; $i++) {
    $f = Join-Path $Work ('um-r13-seq-{0}.json' -f $i)
    $start = $rng.Next(0, $pool.Count + 1)
    if ($start -lt $pool.Count) { [System.IO.File]::WriteAllText($f, (Get-Record $pool[$start] 'S')) }
    $steps = @()
    foreach ($k in 1..3) {
        $stamp = $pool[$rng.Next(0, $pool.Count)]
        $r = Wait-Writer (Start-Writer (New-UmSshReceiptJob $f $ascii.GetBytes((Get-Record $stamp ('W' + $k))) 0))
        if ($r -ceq 'pending') { throw ('writer {0} of sequence {1} never ended' -f $k, $i) }
        $steps +='{0}~{1}' -f $stamp, (Read-Name $f)
    }
    'C|{0}|{1}|{2}' -f $i, $(if ($start -lt $pool.Count) { Get-Record $pool[$start] 'S' } else { 'ABSENT' }), ($steps -join '|')
}
# D: a newer record that cannot be read (read denied, replace allowed) is not replaced unread.
$f = Join-Path $Work 'um-r13-unread.json'
[System.IO.File]::WriteAllText($f, (Get-Record $new 'S'))
$sid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value
& icacls.exe $f /deny ('*' + $sid + ':(RD)') | Out-Null
try { [void][System.IO.File]::ReadAllBytes($f); throw 'fixture D: the record is still readable' }
catch [System.UnauthorizedAccessException] { }
$dr =Wait-Writer (Start-Writer (New-UmSshReceiptJob $f $ascii.GetBytes((Get-Record $old 'A')) 0))
& icacls.exe $f /reset | Out-Null
'D|{0}|{1}' -f $dr, (Read-Name $f)
# E: the time compared is the top-level atUtc as JSON reads it, however the key is spelled.
$escaped = '{"outcome":"timeout","\u0061tUtc":"' + $new + '"}'
$nestedFirst = '{"meta":{"atUtc":"2999-01-01T00:00:00.0000000Z"},"outcome":"timeout","atUtc":"' + $new + '"}'
$nestedOnly = '{"meta":{"atUtc":"' + $new + '"},"outcome":"timeout"}'
$inArray = '{"atUtc":["' + $new.Substring(0, 11) + '","' + $new.Substring(11) + '"]}'
$sameInstant = '{"atUtc":"2021-01-01T00:00:00Z"}'
$k = 0
foreach ($have in $escaped, $nestedFirst, $nestedOnly, $inArray, $sameInstant) {
    $f = Join-Path $Work ('um-r13-json-{0}.json' -f $k)
    [System.IO.File]::WriteAllText($f, $have)
    $er = Wait-Writer (Start-Writer (New-UmSshReceiptJob $f $ascii.GetBytes((Get-Record $mid 'A')) 0))
    'E|{0}|{1}|{2}' -f $k, $er, [int]((Read-Name $f) -ceq $have)
    $k++
}
# F: a spelling that differs only in letter case is the same file, so it shares the writer's mutex.
$lower = Join-Path $Work 'um-r13-case.json'
$at = Start-Writer (New-UmSshReceiptJob $lower $ascii.GetBytes((Get-Record $old 'A')) 0 0 4000)
[System.Threading.Thread]::Sleep(1000)
$br = Wait-Writer (Start-Writer (New-UmSshReceiptJob (Join-Path $Work 'UM-R13-CASE.json') $ascii.GetBytes((Get-Record $new 'B')) 0))
$ar = Wait-Writer $at
'F|{0}|{1}' -f $br, $ar
'END'
"""

    def test_R13_an_older_record_never_replaces_a_newer_one_and_a_held_writer_blocks_nobody(self):
        """Two writers of one receipt. (A) The older one, held before its open, replaced the newer record. (B) The
        older one, abandoned but still holding the one new-file name, made the newer one fail, so neither record landed.
        (C) Exact oracle over generated sequences: a record replaces what is there unless what is there carries a time
        later than its own and not later than now (a time in the future is a wrong clock, not a newer record)."""
        harness = self.tmp / "um-r13-order-harness.ps1"
        harness.write_text(self.ORDER_HARNESS, encoding="ascii")
        now = time.strftime("%Y-%m-%dT%H:%M:%S.0000000Z", time.gmtime())

        def stamp_of(record):
            return json.loads(record)["atUtc"] if record.startswith("{") else ""

        for label, shell in self._shells():
            with self.subTest(shell=label):
                work = self.tmp / ("order-%d" % len(list(self.tmp.glob("order-*"))))
                work.mkdir()
                result = _run_child([shell or self.pwsh, "-NoProfile", "-NonInteractive", "-File", self._utf8_file(harness),
                                     "-Script", str(UM_SSH), "-Work", str(work)], timeout=600, cwd=str(self.tmp))
                lines = result.stdout.splitlines()
                text = result.stdout[-3000:] + result.stderr[-3000:]
                self.assertEqual(result.returncode, 0, text)
                self.assertTrue(lines and lines[-1] == "END", text)
                a = [l for l in lines if l.startswith("A|")][0].split("|")
                self.assertIn('"name": "B"', a[3], "the older writer replaced the newer record\n" + text)
                self.assertEqual(a[1:3], ["ok", "refused"], text)
                b = [l for l in lines if l.startswith("B|")][0].split("|")
                self.assertEqual(b[1:4], ["0", "ok", "ok"], "the newer writer was refused\n" + text)
                self.assertIn('"name": "B"', b[4], text)
                rows = [l.split("|") for l in lines if l.startswith("C|")]
                self.assertEqual(len(rows), 120, text)
                bad = []
                for row in rows:
                    have = row[2]
                    for k, step in enumerate(row[3:], 1):
                        mine, got = step.split("~", 1)
                        record = '{"atUtc": "%s", "name": "W%d"}' % (mine, k) if mine else "plain W%d" % k
                        theirs = stamp_of(have) if have != "ABSENT" else ""
                        want = have if mine and theirs and mine < theirs <= now else record
                        if got != want:
                            bad.append((row[1], k, have, mine, got))
                        have = got
                self.assertEqual(bad[:5], [], "%s: %d writes disagree with the oracle" % (label, len(bad)))
                d = [l for l in lines if l.startswith("D|")][0].split("|", 2)
                self.assertEqual(d[1], "refused", "a record that could not be read was replaced\n" + text)
                self.assertIn('"name": "S"', d[2], text)
                # escaped key and nested-then-top-level: the newer record stays. A nested time, or one that is not a
                # string, orders nothing; the same instant written without its fraction is not newer.
                self.assertEqual([l for l in lines if l.startswith("E|")],
                                 ["E|0|refused|1", "E|1|refused|1", "E|2|ok|0", "E|3|ok|0", "E|4|ok|0"], text)
                self.assertEqual([l for l in lines if l.startswith("F|")][0].split("|")[1:], ["refused", "ok"],
                                 "a second writer of the same file ran inside the first one's step\n" + text)
                self.assertEqual([p.name for p in work.iterdir() if p.name.endswith(".um-ssh-tmp")], [], text)

    def test_R13_a_receipt_name_close_to_the_component_limit_is_still_written(self):
        """A new-file name made by adding to the receipt's pushed a valid 246-character name past the 255-character
        NTFS component limit. PowerShell 7 only: Windows PowerShell 5.1 refuses a path this long by itself."""
        self._place(self.explicit_key)
        folder, _ = self._receipt_folder(False)
        receipt = folder / ("a" * 241 + ".json")
        extended = "\\\\?\\" + str(receipt)
        self.addCleanup(lambda: os.path.exists(extended) and os.remove(extended))
        rc, out, text, _ = self._run_inner(self._receipt_inner(receipt, 2))
        self.assertEqual(rc, 124, text)
        self.assertTrue(os.path.isfile(extended), "no receipt\n" + text)
        with open(extended, encoding="ascii") as written:
            self.assertIn('"outcome"', written.read(), text)
        self.assertEqual(os.listdir("\\\\?\\" + str(folder)), [receipt.name], text)

    def test_R13_a_test_seam_variable_alone_changes_nothing(self):
        """MLV_UM_SSH_TEST_STALL inherited by an ordinary call held or dropped its work. It is read only by a call that
        also binds -SshPath, the test seam every stall row passes."""
        key = self._place(self.explicit_key)
        env = dict(os.environ, USERPROFILE=str(self.profile), MLV_UM_SSH_TEST_STALL="normalize=60000")
        env.pop("MLV_UM_SSH_KEY", None)
        for label, shell in self._shells():
            with self.subTest(shell=label):
                result = _run_child([shell or self.pwsh, "-NoProfile", "-NonInteractive", "-File", self._utf8_file(self.script),
                                     "-Command", "x", "-ResolveKeyOnly", "-TimeoutSeconds", "20", "-KeyPath", str(key)],
                                    timeout=RUN_DEADLINE, env=env, cwd=str(self.tmp))
                text = result.stdout + result.stderr
                self.assertEqual(result.returncode, 0, text)
                self.assertEqual(result.stdout.strip(), str(key), text)

    def test_R13_a_receipt_name_that_was_a_link_is_said_on_stderr(self):
        """A hard link at the receipt name is replaced, not written through, and nothing said so."""
        self._place(self.explicit_key)
        for label, shell in self._shells():
            with self.subTest(shell=label):
                folder, receipt = self._receipt_folder(False)
                shared = folder / "shared.json"
                shared.write_text(self.OLDER, encoding="ascii")
                os.link(shared, receipt)
                rc, out, text, _ = self._run_inner(self._receipt_inner(receipt, 2), shell=shell)
                self.assertEqual(rc, 124, text)
                self.assertIn("the receipt name was a link", text)
                self.assertEqual(shared.read_text(encoding="ascii"), self.OLDER, text)
                self.assertIn('"outcome"', receipt.read_text(encoding="ascii"), text)
        with self.subTest(case="an ordinary receipt says nothing about links"):
            _, receipt = self._receipt_folder(True)
            rc, out, text, _ = self._run_inner(self._receipt_inner(receipt, 2))
            self.assertEqual(rc, 124, text)
            self.assertNotIn("was a link", text)

    # ---- r3 (PR #1227): the writer on its own, loaded from the script's own functions --------------------

    JOB_PRELUDE = r"""
param([string]$Script, [string]$Work)
$ErrorActionPreference = 'Stop'
$ast = [System.Management.Automation.Language.Parser]::ParseFile($Script, [ref]$null, [ref]$null)
foreach ($name in @('Get-UmSshNative', 'New-UmSshReceiptJob')) {
    $fn = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -ceq $name }, $true)
    if (-not $fn) { 'MISSING ' + $name; exit 3 }
    . ([scriptblock]::Create($fn.Extent.Text))
}
foreach ($v in @('casMethod', 'umSshNative')) {
    $as = $ast.Find({ param($a) $a -is [System.Management.Automation.Language.AssignmentStatementAst] -and
        $a.Left -is [System.Management.Automation.Language.VariableExpressionAst] -and $a.Left.VariablePath.UserPath -ceq $v }, $true)
    if (-not $as) { 'MISSING $' + $v; exit 3 }
    . ([scriptblock]::Create($as.Extent.Text))
}
$utf8 = [System.Text.Encoding]::UTF8
function Get-Bytes([string]$Stamp, [string]$Name) { [System.Text.Encoding]::ASCII.GetBytes('{"atUtc": "' + $Stamp + '", "name": "' + $Name + '"}') }
function Wait-Writer($Task) { try { if (-not $Task.Wait(30000)) { return 'pending' }; 'ok' } catch { 'refused' } }
$sid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value
"""

    def _job_rows(self, body, shell, source=None):
        """Run JOB_PRELUDE + body against the script (or a mutant of it); return the lines between start and END."""
        count = len(list(self.tmp.glob("um-r14-*.ps1")))
        harness = self.tmp / ("um-r14-%d.ps1" % count)
        harness.write_text(self.JOB_PRELUDE + body + "\n'END'\n", encoding="ascii")
        script = UM_SSH
        if source is not None:
            script = self.tmp / ("um-r14-mutant-%d.ps1" % count)
            script.write_text(source, encoding="ascii")
        work = self.tmp / ("job-%d" % count)
        work.mkdir()
        result = _run_child([shell or self.pwsh, "-NoProfile", "-NonInteractive", "-File", self._utf8_file(harness),
                             "-Script", str(script), "-Work", str(work)], timeout=600, cwd=str(self.tmp))
        lines = result.stdout.splitlines()
        text = result.stdout[-3000:] + result.stderr[-3000:]
        self.assertEqual(result.returncode, 0, text)
        self.assertTrue(lines and lines[-1] == "END", text)
        return lines[:-1], work

    def test_R14_a_newer_writer_waits_out_a_hold_that_ends_within_its_grace(self):
        """This process holds the receipt's mutex, as another writer in its compare-and-rename step does, writes that
        writer's record and lets go while the call still has grace. The call tried the mutex once and gave up, so the
        older record stayed. Now it waits, compares and publishes: over an older record it lands, a newer one it keeps.
        A hold that outlasts the grace is refused and said, and the name is as the holder left it."""
        import ctypes
        import datetime
        import hashlib
        import threading
        from ctypes import wintypes
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.CreateMutexW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.LPCWSTR]
        kernel32.CreateMutexW.restype = wintypes.HANDLE
        kernel32.ReleaseMutex.argtypes = [wintypes.HANDLE]
        kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
        self._place(self.explicit_key)
        for label, shell in self._shells():
            for case in ("older holder", "newer holder", "hold outlasts the grace"):
                with self.subTest(shell=label, case=case):
                    folder, receipt = self._receipt_folder(False)
                    name = "Global\\um-ssh-receipt-" + hashlib.sha256(str(receipt).upper().encode("utf-8")).hexdigest().upper()
                    held, done, seen = threading.Event(), threading.Event(), []

                    def holder():
                        handle = kernel32.CreateMutexW(None, True, name)
                        try:
                            held.set()
                            while not done.is_set() and not list(folder.glob("*.um-ssh-tmp")):
                                time.sleep(0.01)
                            seen.append(bool(list(folder.glob("*.um-ssh-tmp"))))
                            if case == "hold outlasts the grace":
                                receipt.write_text(self.OLDER, encoding="ascii")
                                done.wait(RUN_DEADLINE)
                                return
                            time.sleep(0.3)
                            stamp = "2000-01-01T00:00:00.0000000Z"
                            if case == "newer holder":
                                stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f0Z")
                            receipt.write_text('{"atUtc": "%s", "name": "holder"}' % stamp, encoding="ascii")
                        finally:
                            kernel32.ReleaseMutex(handle)
                            kernel32.CloseHandle(handle)

                    thread = threading.Thread(target=holder)
                    thread.start()
                    try:
                        self.assertTrue(held.wait(30))
                        rc, out, text, _ = self._run_inner(self._receipt_inner(receipt, 2), shell=shell)
                    finally:
                        done.set()
                        thread.join(60)
                    self.assertEqual(seen, [True], "the call's writer never reached the mutex\n" + text)
                    self.assertEqual(rc, 124, text)
                    have = receipt.read_text(encoding="ascii")
                    if case == "older holder":
                        self.assertIn('"outcome"', have, "the newer record was dropped\n" + text)
                        self.assertNotIn("timeout receipt not written", text)
                    elif case == "newer holder":
                        self.assertIn('"name": "holder"', have, text)
                        self.assertIn("a newer timeout record is already under the receipt name", text)
                    else:
                        self.assertEqual(have, self.OLDER, text)
                        self.assertIn("timeout receipt not written", text)
                    self.assertEqual([p.name for p in folder.iterdir()], [receipt.name], text)

    def test_R14_the_wait_for_the_mutex_is_what_is_left_of_the_grace(self):
        """Catalogue TB-01: the grant of the one mutex wait, swept over the time left when the writer is set up (spent,
        inside the grace, past Int32) and the time gone since, against the exact max(0, min(Int32, left - gone)). A
        negative grant would be WaitOne(-1), a wait with no end. RED side: two mutants."""
        lefts = [-(10 ** 12), -5000, -1] + list(range(0, 2101, 100)) + [2 ** 31 - 1, 2 ** 31, 10 ** 12]
        gones = [0, 1] + list(range(100, 3001, 100)) + [2 ** 31, 2 * 10 ** 12]
        body = r"""
$f = Join-Path $Work 'grant.json'
foreach ($left in [long[]]@(__LEFTS__)) {
    $job = New-UmSshReceiptJob $f (Get-Bytes '2000-01-01T00:00:00.0000000Z' 'G') 0 0 0 $left
    if (-not $job.Grant) { 'NOGRANT'; break }
    $grant = $job.Grant.Compile()
    foreach ($gone in [long[]]@(__GONES__)) { 'G|{0}|{1}|{2}' -f $left, $gone, $grant.Invoke($gone) }
}
""".replace("__LEFTS__", ",".join(map(str, lefts))).replace("__GONES__", ",".join(map(str, gones)))

        def wrong(rows):
            bad = []
            for row in rows:
                _, left, gone, got = row.split("|")
                if int(got) != max(0, min(2 ** 31 - 1, int(left) - int(gone))):
                    bad.append(row)
            return bad

        for label, shell in self._shells():
            with self.subTest(shell=label):
                rows, _ = self._job_rows(body, shell)
                self.assertEqual(len(rows), len(lefts) * len(gones), rows[:5])
                self.assertEqual(wrong(rows)[:5], [])
        source = UM_SSH.read_text(encoding="ascii")
        for name, old, new in (("the time gone is not taken off", "$X::Subtract($X::Constant($MutexLeftMs), $gone)", "$X::Constant($MutexLeftMs)"),
                               ("a spent grace is not held at zero", "$X::Constant([long]0), $X::Call($minLong", "$X::Constant([long]-1), $X::Call($minLong")):
            with self.subTest(mutant=name):
                self.assertEqual(source.count(old), 1, "mutant site moved: " + old)
                rows, _ = self._job_rows(body, None, source.replace(old, new))
                self.assertNotEqual(wrong(rows), [], "the sweep did not see the mutant '%s'" % name)
        # The grant is read inside the expression that blocks, from the writer's own stopwatch.
        self.assertIn("$X::Invoke($grant, [System.Linq.Expressions.Expression[]]@($X::Property($X::Constant($since), 'ElapsedMilliseconds')))", source)
        self.assertIn("($deadline - $clock.ElapsedMilliseconds)", source)

    def test_R14_two_writers_the_newer_one_survives_in_either_order_of_the_hold(self):
        """A is held between its claim and the rename; B of the same receipt arrives with grace left. Whichever record
        is the newer one stays."""
        body = r"""
$old = '2020-01-01T00:00:00.0000000Z'; $new = '2022-01-01T00:00:00.0000000Z'
foreach ($order in 'older holds', 'newer holds') {
    $first = $old; $second = $new
    if ($order -ceq 'newer holds') { $first = $new; $second = $old }
    $f = Join-Path $Work ('um-r14-{0}.json' -f $order.Replace(' ', '-'))
    $a = New-UmSshReceiptJob $f (Get-Bytes $first 'A') 0 0 1500
    $b = New-UmSshReceiptJob $f (Get-Bytes $second 'B') 0 0 0 30000
    $at = [System.Threading.Tasks.Task]::Run($a.Write)
    [System.Threading.Thread]::Sleep(400)
    $bt = [System.Threading.Tasks.Task]::Run($b.Write)
    $br = Wait-Writer $bt; $ar = Wait-Writer $at
    '{0}|{1}|{2}|{3}' -f $order, $ar, $br, [System.IO.File]::ReadAllText($f)
}
"""
        for label, shell in self._shells():
            with self.subTest(shell=label):
                rows, work = self._job_rows(body, shell)
                got = [row.split("|", 3) for row in rows]
                self.assertEqual([g[:3] for g in got], [["older holds", "ok", "ok"], ["newer holds", "ok", "refused"]], rows)
                self.assertIn('"name": "B"', got[0][3], "the newer record was dropped")
                self.assertIn('"name": "A"', got[1][3], "the older writer replaced the newer record")
                self.assertEqual([p.name for p in work.iterdir() if p.name.endswith(".um-ssh-tmp")], [])

    def test_R14_a_writer_that_starts_after_the_caller_gave_up_creates_no_file(self):
        """Dispatched late in a long-lived host, the writer made and wrote its new file and only then saw the claim was
        gone. Its first step reads the claim. The folder here does not exist, so any create fails loudly."""
        body = r"""
$f = Join-Path (Join-Path $Work 'no-such-folder') 'r.json'
$job = New-UmSshReceiptJob $f (Get-Bytes '2000-01-01T00:00:00.0000000Z' 'late') 0
$ab = $job.Abandon.Invoke()
$r = try { [string]$job.Write.Invoke() } catch { 'THROW' }
'L|{0}|{1}' -f $ab, $r
$live = New-UmSshReceiptJob $f (Get-Bytes '2000-01-01T00:00:00.0000000Z' 'live') 0
'C|' + $(try { [string]$live.Write.Invoke() } catch { 'THROW' })
# Dispatched after the grace, before the caller has run its abandon: no file either, and it throws, so it is said.
$spent = New-UmSshReceiptJob (Join-Path $Work 'r.json') (Get-Bytes '2000-01-01T00:00:00.0000000Z' 'spent') 400 0 0 100
'S|' + $(try { [string]$spent.Write.Invoke() } catch { 'THROW' })
# The grace is timed from where the caller read it, not from where the job was set up: time lost between counts.
$sampled = [System.Diagnostics.Stopwatch]::StartNew()
[System.Threading.Thread]::Sleep(300)
$held = New-UmSshReceiptJob (Join-Path $Work 'r.json') (Get-Bytes '2000-01-01T00:00:00.0000000Z' 'held') 0 0 0 200 $sampled
'P|' + $(try { [string]$held.Write.Invoke() } catch { 'THROW' })
# In time at the start, spent while writing, before the claim: nothing is published.
$slow = New-UmSshReceiptJob (Join-Path $Work 'r.json') (Get-Bytes '2000-01-01T00:00:00.0000000Z' 'slow') 0 2500 0 2000
'W|' + $(try { [string]$slow.Write.Invoke() } catch { 'THROW' })
"""
        for label, shell in self._shells():
            with self.subTest(shell=label):
                rows, work = self._job_rows(body, shell)
                self.assertEqual(rows, ["L|0|2", "C|THROW", "S|THROW", "P|THROW", "W|THROW"])
                self.assertEqual(list(work.iterdir()), [])
        self.assertIn("$since = [System.Diagnostics.Stopwatch]::StartNew()   # before the grace is read",
                      UM_SSH.read_text(encoding="ascii"))

    def test_R14_only_one_time_stamp_shape_orders_receipts(self):
        """date, T, hours, minutes and seconds, none to seven digits after the point, Z: only that shape can keep an
        older writer off the name. A minute-only stamp vetoed, and eight or nine digits were rounded first. Generated
        stamps against an exact integer-tick oracle."""
        import datetime
        import random
        import re
        rng = random.Random(1227)
        mine = "2000-01-01T00:00:00.0000001Z"
        stamps = [mine, "2000-01-01T00:00:00.0000002Z", "2000-01-01T00:00:00Z", "2000-01-01T00:00:00.000000Z",
                  "2022-01-01T12:34Z", "2022-01-01T12Z", "2022-01-01Z", "2022-01-01T12:34:56.123456789Z",
                  "2022-01-01T12:34:56.12345678Z", "2022-01-01T12:34:56.Z", "2022-01-01T12:34:56", "2022-01-01T12:34:56z",
                  "2022-01-01t12:34:56Z", "2022-01-01T12:34:56+00:00", "2022-01-01 12:34:56Z", "2022-01-01T12:34:56..1Z",
                  "2022-01-01T1:34:56Z", "2022-1-01T12:34:56Z", "2022-13-01T00:00:00Z", "2022-02-29T00:00:00Z",
                  "2022-01-01T24:00:00Z", "2022-01-01T23:60:00Z", "2022-01-01T23:59:60Z", "0000-01-01T00:00:00Z",
                  "2999-01-01T00:00:00Z", "2022-01-01T12:34:56Z\n", "\uff12022-01-01T12:34:56Z", "2022-01-01T12:34:56.1:2Z",
                  "2022-01-01T12::56Z", "T:.Z", ""]
        for _ in range(200):
            stamp = "%04d-%02d-%02dT%02d:%02d:%02d" % (rng.choice([1999, 2000, 2022, 2999]), rng.randint(1, 13),
                                                       rng.randint(1, 31), rng.randint(0, 24), rng.randint(0, 60), rng.randint(0, 60))
            digits = rng.randint(0, 9)
            if digits:
                stamp += "." + "".join(rng.choice("0123456789") for _ in range(digits))
            stamp += "Z"
            if rng.random() < 0.3:
                at = rng.randrange(len(stamp))
                stamp = stamp[:at] + rng.choice(["", "0", ":", ".", "-", "T", "Z", " "]) + stamp[at + 1:]
            stamps.append(stamp)
        shape = re.compile(r"([0-9]{4})-([0-9]{2})-([0-9]{2})T([0-9]{2}):([0-9]{2}):([0-9]{2})(?:\.([0-9]{1,7}))?Z\Z")
        now = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)

        def ticks(stamp):
            found = shape.match(stamp)
            if not found:
                return None
            try:
                at = datetime.datetime(*[int(v) for v in found.groups()[:6]])
            except ValueError:
                return None
            gone = at - datetime.datetime(1, 1, 1)
            return (gone.days * 86400 + gone.seconds) * 10 ** 7 + int((found.group(7) or "").ljust(7, "0") or "0")

        limit = ticks(now.strftime("%Y-%m-%dT%H:%M:%SZ"))
        want = ["refused" if ticks(s) is not None and ticks(mine) < ticks(s) <= limit else "ok" for s in stamps]
        given = self.tmp / "um-r14-stamps.json"
        given.write_text(json.dumps([{"have": json.dumps({"atUtc": s})} for s in stamps]), encoding="ascii")
        body = r"""
$k = 0
$f = Join-Path $Work 'stamp.json'
foreach ($row in (Get-Content -Raw -LiteralPath '__GIVEN__' | ConvertFrom-Json)) {
    [System.IO.File]::WriteAllText($f, $row.have)
    $job = New-UmSshReceiptJob $f (Get-Bytes '__MINE__' 'mine') 0
    'S|{0}|{1}' -f $k, $(try { [void]$job.Write.Invoke(); 'ok' } catch { 'refused' })
    $k++
}
""".replace("__GIVEN__", str(given).replace("'", "''")).replace("__MINE__", mine)
        for label, shell in self._shells():
            with self.subTest(shell=label):
                rows, _ = self._job_rows(body, shell)
                self.assertEqual(len(rows), len(stamps), rows[:5])
                got = [row.split("|")[2] for row in rows]
                bad = [(s, w, g) for s, w, g in zip(stamps, want, got) if w != g]
                self.assertEqual(bad[:12], [], "%s: %d of %d stamps disagree with the oracle" % (label, len(bad), len(stamps)))

    def test_R14_a_name_that_cannot_be_examined_is_not_replaced_and_it_is_said(self):
        """The look at what holds the name (a link?) failed and the rename went ahead, so a link was replaced with no
        word. Only "no such file or folder" means there is nothing to look at. Here the look is refused by rights: read
        attributes denied on the file and listing denied on its folder, with replacing still allowed. The record has no
        atUtc, so nothing reads the file before the look."""
        body = r"""
$folder = Join-Path $Work 'locked'
[void][System.IO.Directory]::CreateDirectory($folder)
$f = Join-Path $folder 'r.json'
[System.IO.File]::WriteAllText($f, 'THERE')
& icacls.exe $f /deny ('*' + $sid + ':(RA)') | Out-Null
& icacls.exe $folder /deny ('*' + $sid + ':(RD)') | Out-Null
$job = New-UmSshReceiptJob $f ([System.Text.Encoding]::ASCII.GetBytes('NEW')) 0
$r = try { [void]$job.Write.Invoke(); 'ok' } catch { 'refused|' + $_.Exception.GetBaseException().Message }
& icacls.exe $folder /reset | Out-Null
& icacls.exe $f /reset | Out-Null
'X|{0}' -f $r
'H|' + [System.IO.File]::ReadAllText($f)
'N|' + @([System.IO.Directory]::GetFiles($folder)).Count
"""
        for label, shell in self._shells():
            with self.subTest(shell=label):
                rows, _ = self._job_rows(body, shell)
                self.assertEqual(rows[1:], ["H|THERE", "N|1"], rows)
                self.assertIn("could not be examined", rows[0], rows)

    def test_H3_a_test_net_receipt_or_temp_share_cannot_hold_exit_124(self):
        """The same two sites with real unreachable input (TEST-NET-1, RFC 5737; no host answers, no real share):
        a stalled receipt share and a TEMP on it. A host whose stack fails the SMB call fast passes trivially.

        Timed from the child's first statement to its exit, so an exit held by an abandoned wait still counts and the
        shell's own start does not: with TEMP on the share a bare pwsh took 21.4 s to reach its first statement on the
        hub VM (0.0 s to exit), which failed this limit before um-ssh.ps1 ran at all."""
        self._place(self.explicit_key)
        fake_ssh = self._hung_ssh()
        bound = 2
        unc_dir = "\\\\192.0.2.1\\um-ssh-test\\"
        cases = (("receipt", " -ReceiptPath '%sreceipt.json'" % unc_dir, {}),
                 ("TEMP", "", {"TMP": unc_dir, "TEMP": unc_dir}))
        for label, extra, env_extra in cases:
            with self.subTest(case=label):
                inner = ("[Console]::Out.WriteLine('T0|' + [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()); "
                         "& '%s' -Command x -SshPath '%s' -TimeoutSeconds %d -KeyPath '%s'%s; exit $LASTEXITCODE") % (
                    str(self.script).replace("'", "''"), str(fake_ssh).replace("'", "''"), bound,
                    str(self.explicit_key).replace("'", "''"), extra)
                rc, out, text, _ = self._run_inner(inner, env_extra)
                ended = time.time()
                self.assertEqual(rc, 124, text)
                started = [line for line in out.splitlines() if line.startswith("T0|")]
                self.assertEqual(len(started), 1, text)
                elapsed = ended - int(started[0][3:]) / 1000.0
                self.assertLess(elapsed, bound + 2 + 9, "the call took %.1f s for a %d s bound\n%s" % (elapsed, bound, text))

    def test_header_no_longer_says_vm_only(self):
        text = UM_SSH.read_text(encoding="utf-8")
        self.assertNotIn("# RUN ON THE VM.", text)
        self.assertIn("id_ed25519_fleet", text)


if __name__ == "__main__":
    unittest.main()
