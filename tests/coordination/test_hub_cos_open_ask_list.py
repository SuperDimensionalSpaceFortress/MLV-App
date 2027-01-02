"""COS-READERS-ALL-ADVISORS-1 r2: runs Test-CosOpenAskList.ps1 (the list of open asks) and Test-PostCosReply.ps1 (the reply helper).

Fixtures only. The parts of the list suite share nothing, so they run at the same time; the tokens are unusable, so a stray gh call fails.
HUB_COS_SCAN_SCRIPT names another scanner for the RED run.
"""
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


HUB = Path(__file__).resolve().parents[2] / 'tools' / 'coordination' / 'hub'
PWSH = ['pwsh.exe', '-NoLogo', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass']
SCAN = os.environ.get('HUB_COS_SCAN_SCRIPT') or str(HUB / 'cos-open-ask-scan.ps1')
# part -> the number of rows it must hold at least (a part that stops early is not green)
PARTS = {'list': 9, 'helper': 9, 'loss': 8, 'recovery': 8, 'rules': 12, 'surface': 12, 'unit': 12}
ENV = {**os.environ, 'GH_TOKEN': 'invalid-token-hermetic-suite', 'GITHUB_TOKEN': 'invalid-token-hermetic-suite'}


class TestOpenAskList(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='hub-cos-list-test-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def run_ps(self, script, *args):
        return subprocess.run([*PWSH, '-File', str(HUB / script), *args], text=True, capture_output=True, timeout=600, cwd=str(self.tmp), env=ENV)

    def test_every_part_is_green(self):
        with ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as pool:
            runs = {p: pool.submit(self.run_ps, 'Test-CosOpenAskList.ps1', '-Part', p, '-ScriptPath', SCAN, '-WorkRoot', str(self.tmp / 'w')) for p in PARTS}
        for part, least in PARTS.items():
            with self.subTest(part=part):
                r = runs[part].result()
                m = re.search(rf'^TESTS part={part} passed=(\d+) failed=0\s*$', r.stdout, re.M)
                self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-500:])
                self.assertIsNotNone(m, r.stdout[-3000:])
                self.assertGreaterEqual(int(m.group(1)), least)

    def test_the_reply_helper_suite_is_green(self):
        r = self.run_ps('Test-PostCosReply.ps1', '-Scratch', str(self.tmp / 'reply'))
        m = re.search(r'^POST_COS_REPLY_TEST total=(\d+) pass=\1 fail=0 ', r.stdout, re.M)
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-500:])
        self.assertIsNotNone(m, r.stdout[-3000:])
        self.assertGreaterEqual(int(m.group(1)), 59)


if __name__ == '__main__':
    unittest.main()
