"""ULTRA-MAGNUS-AGENT-WALK-CREATION-ORDER-1: the Bachelor agent's process-tree walk may only return, and so only stop,
processes that its own root started.

A recorded ParentProcessId is only a number and Windows gives it out again. The behaviour is proven by
tools/testing/test-ultra-magnus-agent-descendant-walk.ps1: the agent's real functions, lifted from its AST, against generated
process tables (their own query seam and a stop recorder) and against real processes that the suite starts itself. The ring
case has its own hard time limit here, because a walk that does not end is the failure it looks for.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SUITE = ROOT / "tools" / "testing" / "test-ultra-magnus-agent-descendant-walk.ps1"
PWSH = shutil.which("pwsh")
RING_LIMIT_SEC = 90
SUITE_LIMIT_SEC = 600


@unittest.skipIf(PWSH is None, "pwsh is not on PATH")
@unittest.skipUnless(os.name == "nt", "runs the Windows agent's PowerShell functions")
class BachelorAgentDescendantWalk(unittest.TestCase):
    def _run(self, limit: int, *extra: str) -> dict:
        proc = subprocess.run(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(SUITE), *extra],
            capture_output=True, text=True, timeout=limit,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        out = json.loads(proc.stdout)
        self.assertEqual(out["status"], "PASS", proc.stdout)
        return out

    def test_a_ring_of_parent_links_ends_within_its_time_limit(self) -> None:
        out = self._run(RING_LIMIT_SEC, "-Only", "ring")
        self.assertEqual(out["cases"], {"ring": "PASS"})

    def test_every_case_holds(self) -> None:
        out = self._run(SUITE_LIMIT_SEC)
        self.assertEqual(
            sorted(out["cases"]),
            sorted([
                "reused-pid", "ring", "equal-stamp", "missing-stamp", "parent-gone", "row-identity",
                "ticks", "sub-ms", "passed-pid", "odd-input", "owner-pid", "callers", "property", "live",
                "reused-mid-walk", "query-bound", "moving-table", "slow-log",
            ]),
        )


if __name__ == "__main__":
    unittest.main()
