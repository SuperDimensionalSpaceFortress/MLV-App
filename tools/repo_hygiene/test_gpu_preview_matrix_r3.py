"""GPU-PREVIEW-MATRIX-PRODUCER-1 r3: the two pinned suites that went red on f355fba06.

test_hidden_spawn_flags.ToolSpawnSitesTests reported the producer's two git children without CREATE_NO_WINDOW and the
gate loaded through ``import verify_consented_footage`` on a mutated sys.path (a module the spawn scan cannot follow).
These rows pin the behaviour behind those reports: every git child carries the hidden-window flag, and the content gate
is the checkout's own tools/gates file, never whatever ``verify_consented_footage`` is already imported or on the path.
"""
from __future__ import annotations

import os
import subprocess
import sys
import types
import unittest
from pathlib import Path
from unittest import mock

from tools.repo_hygiene import gpu_preview_matrix as gpm

ROOT = Path(__file__).resolve().parents[2]
HIDDEN = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0


class GitChildFlagTests(unittest.TestCase):
    def _flags_of_every_git_child(self, call):
        seen = []
        real = subprocess.check_output

        def spy(*args, **kwargs):
            seen.append(kwargs.get("creationflags"))
            return real(*args, **kwargs)

        with mock.patch.object(gpm.subprocess, "check_output", spy):
            call()
        return seen

    def test_r3_committed_consent_runs_git_hidden(self):
        seen = self._flags_of_every_git_child(lambda: gpm.committed_consent(ROOT))
        self.assertTrue(seen)
        self.assertEqual(seen, [HIDDEN] * len(seen))

    def test_r3_git_dirs_runs_git_hidden(self):
        seen = self._flags_of_every_git_child(lambda: gpm._git_dirs(ROOT))
        self.assertTrue(seen)
        self.assertEqual(seen, [HIDDEN] * len(seen))


class GateIdentityTests(unittest.TestCase):
    def test_r3_a_stranger_module_named_like_the_gate_is_never_the_gate(self):
        stranger = types.ModuleType("verify_consented_footage")
        stranger.__file__ = str(ROOT / "elsewhere" / "verify_consented_footage.py")
        stranger.verify = lambda *a, **k: (_ for _ in ()).throw(AssertionError("stranger gate ran"))
        stranger.load_consent_table = lambda: {"clips": {}}
        private = getattr(gpm, "_GATE_MODULE_NAME", "_no_private_gate_name")
        saved = {k: sys.modules.pop(k) for k in ("verify_consented_footage", private) if k in sys.modules}
        try:
            with mock.patch.dict(sys.modules, {"verify_consented_footage": stranger}):
                gate = gpm._gates_module()
                again = gpm._gates_module()
            self.assertIsNot(gate, stranger)
            expected = (ROOT / "tools" / "gates" / "verify_consented_footage.py").resolve()
            self.assertEqual(Path(gate.__file__).resolve(), expected)
            self.assertIs(again, gate)                    # loaded once: a patch on it is seen by the producer
        finally:
            sys.modules.update(saved)

    def test_r3_loading_the_gate_leaves_sys_path_alone(self):
        before = list(sys.path)
        private = getattr(gpm, "_GATE_MODULE_NAME", "_no_private_gate_name")
        saved = {k: sys.modules.pop(k) for k in ("verify_consented_footage", private) if k in sys.modules}
        try:
            gpm._gates_module()
            self.assertEqual(sys.path, before)
        finally:
            sys.path[:] = before
            sys.modules.update(saved)


if __name__ == "__main__":
    unittest.main()
