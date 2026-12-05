"""Guards for the marketing-guide capture tooling (PR 977, CoS G1/G2/G5).

G1: a `reg.exe delete` under marketing/tools may only target the one app settings key,
    named once as $script:RegKey in capture-lib.ps1.
G2: every repo path named in backticks in marketing/README.md resolves at HEAD.
G7: every such delete comes after a Backup-AppSettings call in the same script.
G5: every marketing helper that can drive MLVApp refuses hosts other than the venues.
"""
import pathlib
import re
import unittest

REPO = pathlib.Path(__file__).resolve().parents[2]
MARKETING = REPO / "marketing"
TOOLS = MARKETING / "tools"
APP_KEY = r"HKCU\Software\magiclantern.MLVApp\MLVApp"
HOST_GUARD = re.compile(r"\$env:COMPUTERNAME\s+-notin\s+@\('ULTRA-MAGNUS',\s*'BACHELOR'\)\)\s*\{\s*throw")


class MarketingVenueGuardTests(unittest.TestCase):
    def test_capture_lib_names_the_app_key_once(self):
        lib = (TOOLS / "venue" / "capture-lib.ps1").read_text(encoding="utf-8")
        self.assertIn("$script:RegKey = '" + APP_KEY + "'", lib)

    def test_reg_delete_targets_only_the_app_key_constant(self):
        problems = []
        for script in sorted(TOOLS.rglob("*.ps1")):
            for number, line in enumerate(script.read_text(encoding="utf-8").splitlines(), 1):
                if re.search(r"\breg(\.exe)?\s+delete\b", line, re.IGNORECASE):
                    target = re.search(r"\bdelete\s+(\S+)", line, re.IGNORECASE).group(1)
                    if target not in ("$RegKey", "$script:RegKey"):
                        problems.append(f"{script.relative_to(REPO).as_posix()}:{number}: reg delete of {target}")
        self.assertEqual(problems, [], "\n".join(problems))

    def test_reg_delete_comes_after_a_backup(self):
        # G7: a delete of the app key must follow a Backup-AppSettings call earlier in the same script,
        # or be the delete inside Restore-AppSettings, which only runs after a backup.
        problems = []
        for script in sorted(TOOLS.rglob("*.ps1")):
            lines = script.read_text(encoding="utf-8").splitlines()
            for index, line in enumerate(lines):
                if not re.search(r"\breg(\.exe)?\s+delete\b", line, re.IGNORECASE):
                    continue
                enclosing = None
                for earlier in reversed(lines[:index]):
                    match = re.match(r"\s*function\s+([\w-]+)", earlier)
                    if match:
                        enclosing = match.group(1)
                        break
                backed_up = any(re.match(r"\s*Backup-AppSettings\b", earlier) for earlier in lines[:index])
                if enclosing != "Restore-AppSettings" and not backed_up:
                    problems.append(f"{script.relative_to(REPO).as_posix()}:{index + 1}: reg delete with no Backup-AppSettings before it")
        self.assertEqual(problems, [], "\n".join(problems))

    def test_readme_backticked_paths_resolve(self):
        readme = (MARKETING / "README.md").read_text(encoding="utf-8")
        missing = []
        for token in re.findall(r"`([^`\s]+)`", readme):
            if "/" not in token or any(c in token for c in "<>*\\:"):
                continue
            if not re.search(r"\.(ps1|psm1|py|md|css|html|h|cpp|ui|json|png|pdf)$", token):
                continue
            if not ((MARKETING / token).exists() or (REPO / token).exists()):
                missing.append(token)
        self.assertEqual(missing, [], "README names paths that do not exist: " + ", ".join(missing))

    def test_mlvapp_helpers_refuse_non_venue_hosts(self):
        unguarded = []
        for script in [TOOLS / "grab_window.ps1", TOOLS / "uia.ps1", TOOLS / "set_sliders.ps1",
                       TOOLS / "venue" / "capture-lib.ps1"]:
            if not HOST_GUARD.search(script.read_text(encoding="utf-8")):
                unguarded.append(script.relative_to(REPO).as_posix())
        self.assertEqual(unguarded, [], "no venue host guard: " + ", ".join(unguarded))


if __name__ == "__main__":
    unittest.main()
