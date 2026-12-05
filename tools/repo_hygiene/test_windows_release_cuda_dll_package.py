"""WINDOWS-RELEASE-CUDA-DLL-PACKAGING-1: the Windows release tree must carry igpu_recon_cuda.dll.

tools/release/windows_cuda_dll_package.py is what the Windows release workflow runs on the staged
MLVApp tree before upload. These tests feed it synthetic PE32+ images built here (no binary is
committed), so they run on any OS:

* RED: a staged tree without the DLL is refused (``dll-missing``), as is a text marker file, a DLL
  missing an export the .def names, and a DLL whose import closure is not staged.
* GREEN: a staged tree with a well-formed x86-64 DLL exporting every .def name and importing only
  system DLLs (or DLLs staged beside it) passes.
* The parser never crashes: every truncation and seeded byte flips of a good image either pass
  or raise the typed refusal, nothing else.
* The workflow wiring is pinned: Windows.yml builds the DLL from the repo's own script with the
  NVIDIA-sourced, sha256-pinned CUDA archives and runs ``check`` before the artifact upload.
"""

from __future__ import annotations

import random
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from tools.release import windows_cuda_dll_package as pkg

ROOT = Path(__file__).resolve().parents[2]
DEF_PATH = ROOT / "tools" / "gpu" / "backend" / "igpu_recon_cuda.def"
WINDOWS_WORKFLOW = ROOT / ".github" / "workflows" / "Windows.yml"

SECTION_RVA = 0x1000
SECTION_RAW = 0x200


def make_pe(
    exports: list[str] = (),  # type: ignore[assignment]
    imports: list[str] = ("KERNEL32.dll",),  # type: ignore[assignment]
    delay_imports: list[str] = (),  # type: ignore[assignment]
    *,
    machine: int = 0x8664,
    magic: int = 0x20B,
    dll: bool = True,
    delay_va_form: bool = False,
    image_base: int = 0x180000000,
) -> bytes:
    """A minimal PE32+ image: one section holding the export and import directories."""
    body = bytearray()

    def put(blob: bytes, align: int = 4) -> int:
        while len(body) % align:
            body.append(0)
        at = len(body)
        body.extend(blob)
        return SECTION_RVA + at

    def string(text: str) -> int:
        return put(text.encode("ascii") + b"\0", 1)

    export_rva = export_size = 0
    if exports:
        name_rvas = [string(name) for name in exports]
        names_table = put(b"".join(struct.pack("<I", rva) for rva in name_rvas))
        export_rva = put(struct.pack("<IIHHIIIIIII", 0, 0, 0, 0, string("igpu_recon_cuda.dll"), 1, len(exports), len(exports), 0, names_table, 0))
        export_size = 40
    import_rva = import_size = 0
    if imports:
        name_rvas = [string(name) for name in imports]
        descriptors = b"".join(struct.pack("<IIIII", 0, 0, 0, rva, 0) for rva in name_rvas) + b"\0" * 20
        import_rva = put(descriptors)
        import_size = len(descriptors)
    delay_rva = delay_size = 0
    if delay_imports:
        name_rvas = [string(name) for name in delay_imports]
        rows = []
        for rva in name_rvas:
            if delay_va_form:
                rows.append(struct.pack("<IIIIIIII", 0, image_base + rva, 0, 0, 0, 0, 0, 0))
            else:
                rows.append(struct.pack("<IIIIIIII", 1, rva, 0, 0, 0, 0, 0, 0))
        descriptors = b"".join(rows) + b"\0" * 32
        delay_rva = put(descriptors)
        delay_size = len(descriptors)
    while len(body) % 0x200:
        body.append(0)

    directories = [(0, 0)] * 16
    directories[0] = (export_rva, export_size)
    directories[1] = (import_rva, import_size)
    directories[13] = (delay_rva, delay_size)
    optional = bytearray(240)
    struct.pack_into("<H", optional, 0, magic)
    struct.pack_into("<Q", optional, 24, image_base)
    struct.pack_into("<II", optional, 32, 0x1000, 0x200)
    struct.pack_into("<I", optional, 108, 16)
    for index, (rva, size) in enumerate(directories):
        struct.pack_into("<II", optional, 112 + index * 8, rva, size)
    characteristics = 0x0022 | (0x2000 if dll else 0)
    coff = struct.pack("<HHIIIHH", machine, 1, 0, 0, 0, len(optional), characteristics)
    section = struct.pack("<8sIIIIIIHHI", b".rdata", len(body), SECTION_RVA, len(body), SECTION_RAW, 0, 0, 0, 0, 0x40000040)
    dos = bytearray(64)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 64)
    headers = bytes(dos) + b"PE\0\0" + coff + bytes(optional) + section
    return headers + b"\0" * (SECTION_RAW - len(headers)) + bytes(body)


def def_exports() -> list[str]:
    return pkg.read_def_exports(DEF_PATH)


class _Tmp(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.staged = self.tmp / "MLVApp"
        self.staged.mkdir()
        (self.staged / "MLVApp.exe").write_bytes(make_pe(imports=["KERNEL32.dll"], dll=False))

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def refused(self, tag: str) -> pkg.PackageError:
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.check_staged(self.staged, DEF_PATH)
        self.assertEqual(caught.exception.tag, tag, str(caught.exception))
        return caught.exception


class CheckStagedTests(_Tmp):
    def test_def_file_is_the_export_contract(self) -> None:
        names = def_exports()
        self.assertIn("igpu_recon_create", names)
        self.assertIn("igpu_recon_cuda_error_pending_word", names)
        self.assertNotIn("igpu_recon_cuda", names)  # the LIBRARY line is not an export

    def test_red_a_staged_tree_without_the_dll_is_refused(self) -> None:
        self.refused("dll-missing")

    def test_red_a_text_marker_named_like_the_dll_is_refused(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_text("marker\n", encoding="ascii")
        self.refused("not-pe")

    def test_red_a_directory_named_like_the_dll_is_refused(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").mkdir()
        self.refused("not-a-file")

    def test_green_a_well_formed_dll_with_every_def_export_passes(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), ["KERNEL32.dll", "api-ms-win-crt-runtime-l1-1-0.dll"]))
        report = pkg.check_staged(self.staged, DEF_PATH)
        self.assertEqual(report["required_exports"], len(def_exports()))
        self.assertEqual(report["bundled"], [])
        self.assertIn("kernel32.dll", report["system_imports"])

    def test_red_a_missing_export_is_refused_and_named(self) -> None:
        names = [name for name in def_exports() if name != "igpu_recon_run"]
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(names))
        self.assertIn("igpu_recon_run", self.refused("exports-missing").detail)

    def test_red_an_x86_or_pe32_or_non_dll_image_is_refused(self) -> None:
        for kwargs, tag in (({"machine": 0x14C}, "wrong-machine"), ({"magic": 0x10B}, "wrong-machine"), ({"dll": False}, "not-a-dll")):
            with self.subTest(kwargs=kwargs):
                (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), **kwargs))
                self.refused(tag)

    def test_red_an_unstaged_runtime_import_is_refused_green_once_staged(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), ["KERNEL32.dll", "VCRUNTIME140.dll"]))
        self.assertIn("VCRUNTIME140.dll", self.refused("import-unresolved").detail)
        (self.staged / "vcruntime140.dll").write_bytes(make_pe([], ["KERNEL32.dll"]))
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], ["vcruntime140.dll"])

    def test_red_a_transitive_import_must_be_staged_too(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), ["MSVCP140.dll"]))
        (self.staged / "MSVCP140.dll").write_bytes(make_pe([], ["VCRUNTIME140.dll"]))
        self.assertIn("imported by MSVCP140.dll", self.refused("import-unresolved").detail)
        (self.staged / "VCRUNTIME140.dll").write_bytes(make_pe([], ["KERNEL32.dll"]))
        self.assertEqual(sorted(pkg.check_staged(self.staged, DEF_PATH)["bundled"]), ["MSVCP140.dll", "VCRUNTIME140.dll"])

    def test_red_a_dynamic_cudart_import_must_be_staged(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), ["cudart64_12.dll"]))
        self.refused("import-unresolved")

    def test_red_delay_imports_count_in_both_descriptor_forms(self) -> None:
        for va_form in (False, True):
            with self.subTest(va_form=va_form):
                (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), ["KERNEL32.dll"], ["cudart64_12.dll"], delay_va_form=va_form, image_base=0x10000000))
                self.assertIn("cudart64_12.dll", self.refused("import-unresolved").detail)

    def test_nvcuda_is_a_driver_dll_not_a_bundled_one(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), ["nvcuda.dll", "OPENGL32.dll"]))
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], [])


class ParserNeverCrashesTests(unittest.TestCase):
    """Property: any prefix or byte-flipped variant of a good image is OK or a typed refusal."""

    def outcome(self, data: bytes) -> str:
        try:
            image = pkg.PeImage(data, "fuzz")
            image.exports()
            image.imports()
        except pkg.PackageError as exc:
            return exc.tag
        return "ok"

    def test_every_truncation_is_typed(self) -> None:
        good = make_pe(def_exports(), ["KERNEL32.dll", "VCRUNTIME140.dll"], ["nvcuda.dll"])
        self.assertEqual(self.outcome(good), "ok")
        for length in range(len(good)):
            self.outcome(good[:length])  # raises nothing untyped

    def test_seeded_byte_flips_are_typed(self) -> None:
        good = make_pe(def_exports(), ["KERNEL32.dll"], ["nvcuda.dll"])
        rng = random.Random(20261205)
        for _ in range(3000):
            mutated = bytearray(good)
            for _ in range(rng.randint(1, 4)):
                mutated[rng.randrange(len(mutated))] = rng.randrange(256)
            self.outcome(bytes(mutated))


class StageTests(_Tmp):
    def test_stage_copies_the_runtime_closure_and_checks_it(self) -> None:
        built = self.tmp / "build" / "igpu_recon_cuda.dll"
        built.parent.mkdir()
        built.write_bytes(make_pe(def_exports(), ["KERNEL32.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll"]))
        crt = self.tmp / "crt"
        crt.mkdir()
        (crt / "vcruntime140.dll").write_bytes(make_pe([], ["KERNEL32.dll"]))
        (crt / "vcruntime140_1.dll").write_bytes(make_pe([], ["VCRUNTIME140.dll"]))
        (crt / "msvcp140.dll").write_bytes(make_pe([], ["KERNEL32.dll"]))
        out = self.tmp / "out"
        report = pkg.stage(built, DEF_PATH, out, [crt])
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["igpu_recon_cuda.dll", "vcruntime140.dll", "vcruntime140_1.dll"])
        self.assertEqual(sorted(report["bundled"]), ["vcruntime140.dll", "vcruntime140_1.dll"])

    def test_stage_refuses_a_dependency_found_nowhere(self) -> None:
        built = self.tmp / "igpu_recon_cuda.dll"
        built.write_bytes(make_pe(def_exports(), ["cudart64_12.dll"]))
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.stage(built, DEF_PATH, self.tmp / "out", [])
        self.assertEqual(caught.exception.tag, "import-unresolved")

    def test_stage_refuses_a_non_empty_out_dir(self) -> None:
        built = self.tmp / "igpu_recon_cuda.dll"
        built.write_bytes(make_pe(def_exports()))
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.stage(built, DEF_PATH, self.staged, [])
        self.assertEqual(caught.exception.tag, "out-dir-not-empty")


class CliTests(_Tmp):
    def run_cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-m", "tools.release.windows_cuda_dll_package", *args],
            cwd=ROOT, capture_output=True, text=True, timeout=120, check=False,
        )

    def test_cli_red_then_green(self) -> None:
        red = self.run_cli("check", "--staged-dir", str(self.staged), "--def", str(DEF_PATH))
        self.assertEqual(red.returncode, 3, red.stdout + red.stderr)
        self.assertTrue(red.stdout.startswith("REFUSED dll-missing "), red.stdout)
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports()))
        green = self.run_cli("check", "--staged-dir", str(self.staged), "--def", str(DEF_PATH))
        self.assertEqual(green.returncode, 0, green.stdout + green.stderr)
        self.assertRegex(green.stdout, r"^OK igpu_recon_cuda\.dll sha256=[0-9a-f]{64} ")


class WindowsWorkflowWiringTests(unittest.TestCase):
    """The release workflow builds the DLL from this repo and refuses to upload a tree without it."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = WINDOWS_WORKFLOW.read_text(encoding="utf-8")

    def test_cuda_archives_are_nvidia_sourced_and_sha256_pinned(self) -> None:
        for component, sha in (
            ("cuda_nvcc-windows-x86_64-12.6.85-archive.zip", "3fb9f76b87c37d02f947354be89b718ad5f2c76b6ab47995265bfa3a068a5e14"),
            ("cuda_cudart-windows-x86_64-12.6.77-archive.zip", "7a313bc0c93b1a50bb03aa9783a199ae70c3b66e2d8084da65e8254a8577b925"),
            ("cuda_cuobjdump-windows-x86_64-12.6.77-archive.zip", "b9207c09a5d6b34e6bdd8ff2093b3d101ef85f08b34c8ba8d710050b522661ae"),
            ("cuda_cccl-windows-x86_64-12.6.77-archive.zip", "469b783b6731964170b3d27ae214e97e2a63ec93c57ace3ed4052e6d01261f2e"),
        ):
            with self.subTest(component=component):
                self.assertTrue(component in self.text, f"Windows.yml does not name {component}")
                self.assertTrue(sha in self.text, f"Windows.yml does not pin {component} to sha256 {sha}")
        for url in re.findall(r"https://[^\s'\"]+", self.text):
            if "cuda" in url.lower():
                self.assertTrue(url.startswith("https://developer.download.nvidia.com/compute/cuda/redist/"), url)

    def test_dll_is_built_by_the_tracked_backend_script(self) -> None:
        self.assertTrue("tools\\gpu\\backend\\build-backend-dll.ps1" in self.text, "Windows.yml does not run build-backend-dll.ps1")
        self.assertTrue("-SkipHarness" in self.text, "Windows.yml does not pass -SkipHarness")

    def test_check_runs_on_the_staged_tree_before_the_upload(self) -> None:
        check = self.text.find("tools.release.windows_cuda_dll_package check")
        evidence = self.text.find("name: Generate single-build release evidence")
        upload = self.text.find("name: Save build artifact")
        self.assertGreater(check, 0)
        self.assertLess(check, evidence)
        self.assertLess(check, upload)


if __name__ == "__main__":
    unittest.main()
